#include "dxil_bitcode_check.hpp"

#include "dxil_metadata_reader.hpp"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Bitcode/LLVMBitCodes.h"
#include "llvm/Bitstream/BitstreamReader.h"

#include <algorithm>
#include <optional>
#include <vector>

using namespace llvm;

namespace dxmt::dxil {

namespace {

// No DXIL operation takes more than 18, and the converter calls no other function with any.
constexpr uint32_t kMaxAttributeParameter = 32;
constexpr uint32_t kMaxBlockDepth = 8;
// What LLVM 3 wrote above the type of a switch on ranges.
constexpr uint64_t kSwitchOnRanges = 0x4B5;

struct Type {
  uint32_t code;
  // A pointer's type, a function's number of parameters.
  uint32_t detail;
};

struct Function {
  uint32_t value;
  uint32_t parameters;
  uint64_t body;
};

struct Constants {
  uint32_t first_value;
  // One for each value from the first on: where its operands end.
  std::vector<uint32_t> ends;
  std::vector<uint32_t> operands;

  uint64_t
  end_value() const {
    return first_value + uint64_t(ends.size());
  }
};

// Goes over the blocks as LLVM does, which takes the bodies of the functions last.
class BitcodeCheck {
  using OnRecord = function_ref<Error(uint32_t code)>;
  using OnBlock = function_ref<Error(uint32_t id, uint64_t start)>;

  BitstreamCursor stream;
  BitstreamBlockInfo block_info;
  SmallVector<uint64_t, 64> record;
  uint32_t depth = 0;

  uint32_t version = 0;
  std::vector<Type> types;
  Constants module{};
  uint64_t module_metadata = 0;

  std::vector<Function> functions;
  size_t bodies = 0;

  struct FunctionEntry {
    uint32_t value;
    uint64_t body;
  };
  std::vector<FunctionEntry> function_entries;
  SmallVector<uint64_t, 1> symbol_tables;
  std::optional<uint64_t> symbol_table_offset;

  static Error
  malformed() {
    return metadata_error("DXIL bitcode is malformed");
  }

  static Error
  no_records(uint32_t) {
    return Error::success();
  }

  // Reads a block from behind its number on.
  Error
  read_block(uint32_t id, OnRecord on_record, OnBlock on_block = nullptr) {
    if (depth == kMaxBlockDepth)
      return metadata_error("DXIL bitcode blocks nest too deep");
    depth++;
    unsigned words = 0;
    if (auto error = stream.EnterSubBlock(id, &words))
      return error;
    const uint64_t end = stream.GetCurrentBitNo() + words * 32ull;

    for (;;) {
      const uint64_t start = stream.GetCurrentBitNo();
      auto entry = stream.advance(BitstreamCursor::AF_DontAutoprocessAbbrevs);
      if (!entry)
        return entry.takeError();
      switch (entry->Kind) {
      case BitstreamEntry::Error:
        return malformed();
      case BitstreamEntry::EndBlock:
        // LLVM goes by the length where it skips a block.
        if (stream.GetCurrentBitNo() != end)
          return metadata_error("a DXIL bitcode block doesn't end where its length says");
        depth--;
        return Error::success();
      case BitstreamEntry::SubBlock:
        if (auto error = on_block ? on_block(entry->ID, start) : read_block(entry->ID, no_records))
          return error;
        continue;
      case BitstreamEntry::Record:
        break;
      }

      if (entry->ID == bitc::DEFINE_ABBREV) {
        if (auto error = stream.ReadAbbrevRecord())
          return error;
        continue;
      }
      record.clear();
      StringRef blob;
      auto code = stream.readRecord(entry->ID, record, &blob);
      if (!code)
        return code.takeError();
      // An abbreviation's constants take no bits, so a few of them could stand for any number of values.
      if (record.size() > stream.GetCurrentBitNo() - start)
        return metadata_error("a DXIL bitcode record has more values than bits");
      if (!blob.empty() && id != bitc::STRTAB_BLOCK_ID && id != bitc::SYMTAB_BLOCK_ID &&
          !(id == bitc::METADATA_BLOCK_ID && *code == bitc::METADATA_STRINGS))
        return metadata_error("DXIL bitcode has a blob for a record");
      if (auto error = on_record(*code))
        return error;
    }
  }

  static Error
  check_attribute_parameter(uint64_t parameter) {
    // The function's own attributes are at ~0, the return value's at 0.
    if (uint32_t(parameter) + 1 > kMaxAttributeParameter + 1)
      return metadata_error("DXIL bitcode has an attribute for parameter " + Twine(uint32_t(parameter)));
    return Error::success();
  }

  Error
  read_attributes() {
    return read_block(bitc::PARAMATTR_BLOCK_ID, [&](uint32_t code) -> Error {
      if (code != bitc::PARAMATTR_CODE_ENTRY_OLD)
        return Error::success();
      for (size_t i = 0; i < record.size(); i += 2)
        if (auto error = check_attribute_parameter(record[i]))
          return error;
      return Error::success();
    });
  }

  Error
  read_attribute_groups() {
    return read_block(bitc::PARAMATTR_GROUP_BLOCK_ID, [&](uint32_t code) -> Error {
      if (code != bitc::PARAMATTR_GRP_CODE_ENTRY || record.size() < 2)
        return Error::success();
      return check_attribute_parameter(record[1]);
    });
  }

  Error
  read_types() {
    uint64_t declared = 0;
    auto error = read_block(bitc::TYPE_BLOCK_ID_NEW, [&](uint32_t code) -> Error {
      switch (code) {
      case bitc::TYPE_CODE_NUMENTRY:
        if (record.empty())
          return malformed();
        declared = std::max(declared, record[0]);
        return Error::success();
      case bitc::TYPE_CODE_STRUCT_NAME:
        return Error::success();
      case bitc::TYPE_CODE_POINTER:
        if (record.empty())
          return malformed();
        types.push_back({code, uint32_t(record[0])});
        return Error::success();
      case bitc::TYPE_CODE_FUNCTION:
        if (record.size() < 2)
          return malformed();
        types.push_back({code, uint32_t(record.size() - 2)});
        return Error::success();
      case bitc::TYPE_CODE_FUNCTION_OLD:
        if (record.size() < 3)
          return malformed();
        types.push_back({code, uint32_t(record.size() - 3)});
        return Error::success();
      default:
        types.push_back({code, 0});
        return Error::success();
      }
    });
    if (error)
      return error;
    if (declared > types.size())
      return metadata_error("DXIL bitcode declares " + Twine(declared) + " types and has " + Twine(types.size()));
    return Error::success();
  }

  Error
  read_constants(Constants &constants) {
    // LLVM takes a number without a type for an i32.
    std::optional<Type> type;
    return read_block(bitc::CONSTANTS_BLOCK_ID, [&](uint32_t code) -> Error {
      const size_t size = record.size();
      auto add = [&](std::initializer_list<size_t> operands) -> Error {
        for (size_t i : operands) {
          if (i >= size)
            return malformed();
          constants.operands.push_back(uint32_t(record[i]));
        }
        constants.ends.push_back(constants.operands.size());
        return Error::success();
      };
      switch (code) {
      case bitc::CST_CODE_SETTYPE:
        if (!size || record[0] >= types.size())
          return metadata_error("DXIL bitcode has a constant without a type");
        type = types[record[0]];
        return Error::success();
      case bitc::CST_CODE_DATA:
        if (!type || (type->code != bitc::TYPE_CODE_ARRAY && type->code != bitc::TYPE_CODE_VECTOR))
          return metadata_error("DXIL bitcode has constant data that is neither an array nor a vector");
        return add({});
      case bitc::CST_CODE_AGGREGATE:
        constants.operands.insert(constants.operands.end(), record.begin(), record.end());
        return add({});
      case bitc::CST_CODE_CE_UNOP:
        return add({1});
      case bitc::CST_CODE_CE_BINOP:
      case bitc::CST_CODE_CE_CMP:
        return add({1, 2});
      case bitc::CST_CODE_CE_CAST:
        return add({2});
      case bitc::CST_CODE_CE_GEP:
      case bitc::CST_CODE_CE_INBOUNDS_GEP:
      case bitc::CST_CODE_CE_GEP_WITH_INRANGE_INDEX: {
        // A type before pairs of a type and a value, and flags where there's a range.
        const bool in_range = code == bitc::CST_CODE_CE_GEP_WITH_INRANGE_INDEX;
        const size_t pairs = in_range ? 2 : size % 2;
        if (size < pairs + 2 || (size - pairs) % 2)
          return malformed();
        for (size_t i = pairs + 1; i < size; i += 2)
          constants.operands.push_back(uint32_t(record[i]));
        return add({});
      }
      case bitc::CST_CODE_CE_SELECT:
      case bitc::CST_CODE_CE_SHUFFLEVEC:
        return add({0, 1, 2});
      case bitc::CST_CODE_CE_EXTRACTELT:
        return size == 4 ? add({1, 3}) : add({1, 2});
      case bitc::CST_CODE_CE_INSERTELT:
        return size == 4 ? add({0, 1, 3}) : add({0, 1, 2});
      case bitc::CST_CODE_CE_SHUFVEC_EX:
        return add({1, 2, 3});
      case bitc::CST_CODE_BLOCKADDRESS:
      case bitc::CST_CODE_DSO_LOCAL_EQUIVALENT:
      case bitc::CST_CODE_NO_CFI_VALUE:
        return metadata_error("DXIL bitcode has a constant that DXIL doesn't");
      default:
        return add({});
      }
    });
  }

  // A constant may be made of ones behind it, but not of itself. Those below `known` are checked.
  static Error
  check_constants(const Constants &constants, uint32_t known) {
    enum State : uint8_t { New, Open, Done };
    std::vector<uint8_t> states(constants.ends.size(), New);
    struct Step {
      uint32_t constant;
      uint32_t operand;
    };
    std::vector<Step> path;
    auto open = [&](uint32_t constant) {
      states[constant] = Open;
      path.push_back({constant, constant ? constants.ends[constant - 1] : 0});
    };

    for (uint32_t i = 0; i < states.size(); i++) {
      if (states[i] == New)
        open(i);
      while (!path.empty()) {
        auto &step = path.back();
        if (step.operand == constants.ends[step.constant]) {
          states[step.constant] = Done;
          path.pop_back();
          continue;
        }
        const uint32_t operand = constants.operands[step.operand++];
        if (operand < known)
          continue;
        if (operand < constants.first_value || operand >= constants.end_value())
          return metadata_error("DXIL bitcode has a constant of a value that isn't one");
        const uint32_t next = operand - constants.first_value;
        if (states[next] == Open)
          return metadata_error("DXIL bitcode has a constant that is made of itself");
        if (states[next] == New)
          open(next);
      }
    }
    return Error::success();
  }

  // `count` goes up by the block's, and `values` is how many a value's number has to be below.
  Error
  read_metadata(uint64_t &count, uint64_t values) {
    uint64_t referenced = 0;
    auto error = read_block(bitc::METADATA_BLOCK_ID, [&](uint32_t code) -> Error {
      switch (code) {
      case bitc::METADATA_STRINGS:
        if (record.empty())
          return malformed();
        count += uint32_t(record[0]);
        return Error::success();
      case bitc::METADATA_VALUE:
        if (record.size() != 2 || uint32_t(record[0]) >= types.size())
          return metadata_error("DXIL bitcode has metadata of a value without a type");
        // LLVM would make room for it and number the values after it from there.
        if (uint32_t(record[1]) >= values)
          return metadata_error("DXIL bitcode has metadata of a value that isn't there");
        count++;
        return Error::success();
      case bitc::METADATA_OLD_NODE:
      case bitc::METADATA_OLD_FN_NODE:
        return metadata_error("DXIL bitcode has metadata as it was before LLVM 3.6");
      case bitc::METADATA_NODE:
      case bitc::METADATA_DISTINCT_NODE:
        // One more than the number, and 0 for none.
        for (uint64_t node : record)
          referenced = std::max<uint64_t>(referenced, uint32_t(node));
        count++;
        return Error::success();
      case bitc::METADATA_NAMED_NODE:
        for (uint64_t node : record)
          referenced = std::max<uint64_t>(referenced, uint32_t(node) + 1ull);
        return Error::success();
      case bitc::METADATA_GLOBAL_DECL_ATTACHMENT:
        for (size_t i = 2; i < record.size(); i += 2)
          referenced = std::max<uint64_t>(referenced, uint32_t(record[i]) + 1ull);
        return Error::success();
      case bitc::METADATA_STRING_OLD:
      case bitc::METADATA_LOCATION:
      case bitc::METADATA_GLOBAL_VAR_EXPR:
      case bitc::METADATA_LABEL:
      case bitc::METADATA_STRING_TYPE:
      case bitc::METADATA_COMMON_BLOCK:
      case bitc::METADATA_GENERIC_SUBRANGE:
      case bitc::METADATA_ARG_LIST:
        count++;
        return Error::success();
      default:
        if (code >= bitc::METADATA_GENERIC_DEBUG && code <= bitc::METADATA_MACRO_FILE)
          count++;
        return Error::success();
      }
    });
    if (error)
      return error;
    if (referenced > count)
      return metadata_error("DXIL bitcode has a node of metadata that isn't there");
    return Error::success();
  }

  Error
  read_symbol_table(bool of_module) {
    // LLVM takes a body to start behind the number of its block.
    const uint32_t block_header = stream.getAbbrevIDWidth() + bitc::BlockIDWidth;
    return read_block(bitc::VALUE_SYMTAB_BLOCK_ID, [&](uint32_t code) -> Error {
      if (code != bitc::VST_CODE_FNENTRY)
        return Error::success();
      if (!of_module || record.size() < 2 || !record[1] || record[1] > UINT32_MAX)
        return malformed();
      function_entries.push_back({uint32_t(record[0]), (record[1] - 1) * 32 + block_header});
      return Error::success();
    });
  }

  // Both are there to find a block with, so they have to be at one.
  Error
  check_symbol_table_offsets() const {
    if (symbol_table_offset && !is_contained(symbol_tables, *symbol_table_offset))
      return metadata_error("DXIL bitcode has an offset that isn't its symbol table's");
    for (auto &entry : function_entries) {
      auto function = partition_point(functions, [&](auto &function) { return function.value < entry.value; });
      if (function == functions.end() || function->value != entry.value || function->body != entry.body)
        return metadata_error("DXIL bitcode has an offset that isn't its function's");
    }
    return Error::success();
  }

  Error
  read_function_body() {
    if (bodies == functions.size())
      return metadata_error("DXIL bitcode has a function's body without the function");
    if (!bodies)
      if (auto error = check_constants(module, 0))
        return error;
    auto &function = functions[bodies++];
    function.body = stream.GetCurrentBitNo();

    const uint32_t module_values = module.end_value();
    Constants constants{};
    constants.first_value = module_values + function.parameters;
    uint64_t metadata = module_metadata;
    std::optional<uint64_t> blocks;
    uint64_t instructions = 0;
    bool has_metadata = false;

    auto on_record = [&](uint32_t code) -> Error {
      switch (code) {
      case bitc::FUNC_CODE_DECLAREBLOCKS:
        if (blocks || record.empty())
          return malformed();
        blocks = record[0];
        return Error::success();
      case bitc::FUNC_CODE_INST_SWITCH:
        if (record.empty() || record[0] >> 16 == kSwitchOnRanges)
          return metadata_error("DXIL bitcode has an instruction that DXIL doesn't");
        break;
      case bitc::FUNC_CODE_INST_INVOKE:
      case bitc::FUNC_CODE_INST_RESUME:
      case bitc::FUNC_CODE_INST_LANDINGPAD:
      case bitc::FUNC_CODE_INST_LANDINGPAD_OLD:
      case bitc::FUNC_CODE_INST_CLEANUPRET:
      case bitc::FUNC_CODE_INST_CATCHRET:
      case bitc::FUNC_CODE_INST_CATCHPAD:
      case bitc::FUNC_CODE_INST_CLEANUPPAD:
      case bitc::FUNC_CODE_INST_CATCHSWITCH:
      case bitc::FUNC_CODE_BLOCKADDR_USERS:
        return metadata_error("DXIL bitcode has an instruction that DXIL doesn't");
      }
      instructions++;
      return Error::success();
    };
    auto on_block = [&](uint32_t id, uint64_t) -> Error {
      switch (id) {
      case bitc::CONSTANTS_BLOCK_ID:
        // Both may add values, and the constants' numbers would go on from there.
        if (instructions || has_metadata)
          return metadata_error("DXIL bitcode has a function's constants after its instructions");
        return read_constants(constants);
      case bitc::METADATA_BLOCK_ID:
        has_metadata = true;
        return read_metadata(metadata, UINT64_MAX);
      case bitc::VALUE_SYMTAB_BLOCK_ID:
        return read_symbol_table(false);
      default:
        return read_block(id, no_records);
      }
    };
    if (auto error = read_block(bitc::FUNCTION_BLOCK_ID, on_record, on_block))
      return error;
    if (blocks.value_or(0) > instructions)
      return metadata_error(
          "DXIL bitcode declares " + Twine(*blocks) + " blocks for " + Twine(instructions) + " instructions"
      );
    return check_constants(constants, module_values);
  }

  Error
  read_function(ArrayRef<uint64_t> fields) {
    if (fields.size() < 3 || uint32_t(fields[0]) >= types.size())
      return malformed();
    if (fields.size() > 18 && fields[18])
      return metadata_error("DXIL bitcode has a partition for a function");
    const uint32_t value = module.end_value();
    module.ends.push_back(module.operands.size());
    const bool is_declaration = fields[2];
    if (is_declaration)
      return Error::success();
    auto type = types[uint32_t(fields[0])];
    if (type.code == bitc::TYPE_CODE_POINTER) {
      if (type.detail >= types.size())
        return malformed();
      type = types[type.detail];
    }
    if (type.code != bitc::TYPE_CODE_FUNCTION && type.code != bitc::TYPE_CODE_FUNCTION_OLD)
      return malformed();
    functions.push_back({value, type.detail, 0});
    return Error::success();
  }

  Error
  read_module_record(uint32_t code) {
    if (bodies)
      return metadata_error("DXIL bitcode has a record after its functions");
    ArrayRef<uint64_t> fields = record;
    switch (code) {
    case bitc::MODULE_CODE_GLOBALVAR:
    case bitc::MODULE_CODE_FUNCTION:
    case bitc::MODULE_CODE_COMDAT:
      if (version < 2)
        break;
      // LLVM adds the two up before it holds them to the string table.
      if (fields.size() < 2 || fields[0] > UINT32_MAX || fields[1] > UINT32_MAX)
        return metadata_error("DXIL bitcode has a name outside its string table");
      fields = fields.drop_front(2);
      break;
    }

    switch (code) {
    case bitc::MODULE_CODE_VERSION:
      if (fields.empty())
        return malformed();
      version = fields[0];
      return Error::success();
    case bitc::MODULE_CODE_GLOBALVAR:
      if (fields.size() > 15 && fields[15])
        return metadata_error("DXIL bitcode has a partition for a variable");
      module.ends.push_back(module.operands.size());
      return Error::success();
    case bitc::MODULE_CODE_FUNCTION:
      return read_function(fields);
    case bitc::MODULE_CODE_ALIAS_OLD:
    case bitc::MODULE_CODE_ALIAS:
    case bitc::MODULE_CODE_IFUNC:
      return metadata_error("DXIL bitcode has an alias");
    case bitc::MODULE_CODE_VSTOFFSET:
      // From one word before the module on, as all of them are.
      if (symbol_table_offset || fields.empty() || !fields[0] || fields[0] > UINT32_MAX)
        return malformed();
      symbol_table_offset = (fields[0] - 1) * 32;
      return Error::success();
    default:
      return Error::success();
    }
  }

  Error
  read_module_block(uint32_t id, uint64_t start) {
    switch (id) {
    case bitc::FUNCTION_BLOCK_ID:
      return read_function_body();
    case bitc::VALUE_SYMTAB_BLOCK_ID:
      symbol_tables.push_back(start);
      return read_symbol_table(true);
    }
    // LLVM would read it before the bodies, and it could change how they are read.
    if (bodies)
      return metadata_error("DXIL bitcode has a block after its functions");
    switch (id) {
    case bitc::BLOCKINFO_BLOCK_ID: {
      auto info = stream.ReadBlockInfoBlock();
      if (!info)
        return info.takeError();
      if (!*info)
        return malformed();
      block_info = std::move(**info);
      return Error::success();
    }
    case bitc::PARAMATTR_BLOCK_ID:
      return read_attributes();
    case bitc::PARAMATTR_GROUP_BLOCK_ID:
      return read_attribute_groups();
    case bitc::TYPE_BLOCK_ID_NEW:
      return read_types();
    case bitc::CONSTANTS_BLOCK_ID:
      return read_constants(module);
    case bitc::METADATA_BLOCK_ID:
      return read_metadata(module_metadata, module.end_value());
    default:
      return read_block(id, no_records);
    }
  }

  Error
  read_module() {
    if (auto error = read_block(
            bitc::MODULE_BLOCK_ID, [&](uint32_t code) { return read_module_record(code); },
            [&](uint32_t id, uint64_t start) { return read_module_block(id, start); }
        ))
      return error;
    if (!bodies)
      if (auto error = check_constants(module, 0))
        return error;
    return check_symbol_table_offsets();
  }

public:
  // LLVM counts from behind the magic number.
  BitcodeCheck(StringRef bitcode) : stream(bitcode.drop_front(4)) {
    stream.setBlockInfo(&block_info);
  }

  Error
  Check() {
    bool is_identified = false;
    bool has_module = false;
    // LLVM takes what's this close to the end for padding.
    while (is_identified || stream.getCurrentByteNo() + 8 < stream.SizeInBytes()) {
      auto entry = stream.advance(BitstreamCursor::AF_DontAutoprocessAbbrevs);
      if (!entry)
        return entry.takeError();
      if (entry->Kind != BitstreamEntry::SubBlock || (is_identified && entry->ID != bitc::MODULE_BLOCK_ID))
        return malformed();
      is_identified = entry->ID == bitc::IDENTIFICATION_BLOCK_ID;
      if (entry->ID != bitc::MODULE_BLOCK_ID) {
        if (auto error = read_block(entry->ID, no_records))
          return error;
        continue;
      }
      if (has_module)
        return metadata_error("DXIL bitcode has more than one module");
      has_module = true;
      if (auto error = read_module())
        return error;
    }
    return Error::success();
  }
};

} // namespace

Error
check_bitcode(StringRef bitcode) {
  return BitcodeCheck(bitcode).Check();
}

} // namespace dxmt::dxil
