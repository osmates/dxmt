#include "dxil_metadata.hpp"

#include "dxil_bitcode_check.hpp"
#include "dxil_metadata_reader.hpp"

#include "llvm/Bitcode/BitcodeReader.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MemoryBufferRef.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <optional>

using namespace llvm;

namespace dxmt::dxil {

uint32_t
read_u32le(const unsigned char *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

// Far above any real shader. What the reader allocates grows with what it reads.
constexpr uint32_t kMaxBitcodeSize = 16 << 20;

Expected<StringRef>
extract_dxil_bitcode(StringRef chunk) {
  const unsigned char *q = reinterpret_cast<const unsigned char *>(chunk.data());
  if (chunk.size() < 24)
    return metadata_error("truncated DXIL program header");
  uint64_t program_size = read_u32le(q + 4) * 4ull;
  if (program_size < 24 || program_size > chunk.size())
    return metadata_error("DXIL program size out of bounds");
  if (read_u32le(q + 8) != 0x4C495844)
    return metadata_error("bad DXIL program header magic");
  uint32_t bitcode_offset = read_u32le(q + 16);
  uint32_t bitcode_size = read_u32le(q + 20);
  const uint64_t room = program_size - 8;
  if (bitcode_offset > room || bitcode_size > room - bitcode_offset)
    return metadata_error("DXIL bitcode range out of bounds");
  if (bitcode_size > kMaxBitcodeSize)
    return metadata_error("DXIL bitcode too large");
  auto bitcode = chunk.substr(8 + (size_t)bitcode_offset, bitcode_size);
  if (bitcode.size() < 4 || !isRawBitcode(bitcode.bytes_begin(), bitcode.bytes_end()))
    return metadata_error("DXIL program is not bitcode");
  return bitcode;
}

Expected<SignatureElement>
parse_signature_element(MetadataReader r) {
  using Indices = std::vector<uint32_t>;
  auto element =
      r.slice(0, 10)
          .asMappedTuple<
              uint32_t, std::string, uint32_t, uint32_t, Indices, uint32_t, uint32_t, uint32_t, int32_t, int32_t>(
              [](uint32_t id, std::string name, uint32_t component_type, uint32_t semantic_kind, Indices indices,
                 uint32_t interpolation, uint32_t rows, uint32_t cols, int32_t start_row, int32_t start_col) {
                SignatureElement out;
                out.id = id;
                out.name = std::move(name);
                std::transform(out.name.begin(), out.name.end(), out.name.begin(), ::toupper);
                out.component_type = static_cast<ComponentType>(component_type);
                out.semantic_kind = static_cast<SemanticKind>(semantic_kind);
                out.interpolation = static_cast<InterpolationMode>(interpolation);
                out.semantic_indices = std::move(indices);
                out.rows = rows;
                out.cols = cols;
                out.start_row = start_row;
                out.start_col = start_col;
                return out;
              }
          );
  if (!element)
    return element.takeError();

  // A signature has 32 registers of four columns; an element without a place starts at row and column -1.
  if (element->rows < 1 || element->rows > 32 || element->start_row < -1 ||
      element->start_row > 32 - (int32_t)element->rows)
    return metadata_error("signature element rows out of a signature's range");
  if (element->cols < 1 || element->cols > 4 || element->start_col < -1 ||
      element->start_col > 4 - (int32_t)element->cols)
    return metadata_error("signature element columns out of a register's range");
  if (element->semantic_indices.size() < element->rows)
    return metadata_error("signature element with fewer semantic indices than rows");
  return std::move(*element);
}

Expected<std::vector<SignatureElement>>
parse_signature(MetadataReader r) {
  std::vector<SignatureElement> out;
  if (r.isNull())
    return out;
  auto count = r.operandCount();
  if (!count)
    return count.takeError();
  out.reserve(*count);
  for (unsigned i = 0; i < *count; ++i) {
    auto element = parse_signature_element(r.operand(i));
    if (!element)
      return element.takeError();
    out.push_back(std::move(*element));
  }
  return out;
}

Expected<Resource>
parse_resource(MetadataReader r, ResourceClass resource_class) {
  auto res = r.slice(0, 6).asMappedTuple<uint32_t, Ignore, Ignore, uint32_t, uint32_t, uint32_t>(
      [resource_class](uint32_t id, Ignore, Ignore, uint32_t space, uint32_t lower_bound, uint32_t range_size) {
        Resource out;
        out.resource_class = resource_class;
        out.id = id;
        out.space = space;
        out.lower_bound = lower_bound;
        out.range_size = range_size;
        return out;
      }
  );
  if (!res)
    return res.takeError();

  MetadataReader tags;
  switch (resource_class) {
  case ResourceClass::SRV: {
    auto shape = r.slice(6, 2).asMappedTuple<uint32_t, uint32_t>([](uint32_t kind, uint32_t sample_count) {
      return std::make_pair(static_cast<ResourceKind>(kind), sample_count);
    });
    if (!shape)
      return shape.takeError();
    std::tie(res->kind, res->sample_count) = *shape;
    tags = r.operand(8);
    break;
  }
  case ResourceClass::UAV: {
    auto shape = r.slice(6, 4).asMappedTuple<uint32_t, bool, bool, bool>([](uint32_t kind, bool globally_coherent,
                                                                            bool has_counter, bool rasterizer_ordered) {
      return std::make_tuple(static_cast<ResourceKind>(kind), globally_coherent, has_counter, rasterizer_ordered);
    });
    if (!shape)
      return shape.takeError();
    std::tie(res->kind, res->globally_coherent, res->has_counter, res->rasterizer_ordered) = *shape;
    tags = r.operand(10);
    break;
  }
  case ResourceClass::CBV: {
    res->kind = ResourceKind::CBuffer;
    auto cbuffer_size = r.operand(6).asUint();
    if (!cbuffer_size)
      return cbuffer_size.takeError();
    res->cbuffer_size = *cbuffer_size;
    tags = r.operand(7);
    break;
  }
  case ResourceClass::Sampler: {
    res->kind = ResourceKind::Sampler;
    auto sampler_kind = r.operand(6).asUint();
    if (!sampler_kind)
      return sampler_kind.takeError();
    res->element_type = *sampler_kind;
    tags = r.operand(7);
    break;
  }
  }

  if (!tags.isNull()) {
    auto pair_count = tags.operandCount();
    if (!pair_count)
      return pair_count.takeError();
    for (unsigned i = 0; i + 1 < *pair_count; i += 2) {
      auto tag = tags.operand(i).asUint();
      if (!tag)
        return tag.takeError();
      auto value = tags.operand(i + 1).asUint();
      if (!value)
        return value.takeError();
      switch (static_cast<ResourceTag>(*tag)) {
      case ResourceTag::TypedBufferElementType:
        res->element_type = *value;
        break;
      case ResourceTag::StructuredBufferElementStride:
        res->element_stride = *value;
        break;
      default:
        break;
      }
    }
  }
  return std::move(*res);
}

Expected<std::vector<Resource>>
parse_resource_list(MetadataReader r, ResourceClass resource_class) {
  std::vector<Resource> out;
  if (r.isNull())
    return out;
  auto count = r.operandCount();
  if (!count)
    return count.takeError();
  out.reserve(*count);
  for (unsigned i = 0; i < *count; ++i) {
    auto resource = parse_resource(r.operand(i), resource_class);
    if (!resource)
      return resource.takeError();
    out.push_back(std::move(*resource));
  }
  return out;
}

Expected<std::vector<Resource>>
parse_resource_group(MetadataReader r) {
  std::vector<Resource> out;
  if (r.isNull())
    return out;
  const ResourceClass classes[] = {ResourceClass::SRV, ResourceClass::UAV, ResourceClass::CBV, ResourceClass::Sampler};
  auto count = r.operandCount();
  if (!count)
    return count.takeError();
  for (unsigned i = 0; i < *count && i < 4; ++i) {
    auto list = parse_resource_list(r.operand(i), classes[i]);
    if (!list)
      return list.takeError();
    out.insert(out.end(), std::make_move_iterator(list->begin()), std::make_move_iterator(list->end()));
  }
  return out;
}

Expected<NumThreads>
parse_num_threads(MetadataReader r) {
  auto num_threads = r.slice(0, 3).asMappedTuple<uint32_t, uint32_t, uint32_t>([](uint32_t x, uint32_t y, uint32_t z) {
    return NumThreads{x, y, z};
  });
  if (!num_threads)
    return num_threads.takeError();
  auto [x, y, z] = *num_threads;
  if (x < 1 || x > 1024 || y < 1 || y > 1024 || z < 1 || z > 64 || x * y * z > 1024)
    return metadata_error("thread group size out of Direct3D's range");
  return *num_threads;
}

Expected<Property>
parse_property(EntryPropertyTag tag, MetadataReader r) {
  Property property{};
  property.tag = tag;
  switch (tag) {
  case EntryPropertyTag::ShaderFlags: {
    auto flags = r.asUint64();
    if (!flags)
      return flags.takeError();
    property.shader_flags = *flags;
    break;
  }
  case EntryPropertyTag::NumThreads: {
    auto num_threads = parse_num_threads(std::move(r));
    if (!num_threads)
      return num_threads.takeError();
    property.num_threads = *num_threads;
    break;
  }
  case EntryPropertyTag::GSState: {
    auto state = r.slice(0, 5).asMappedTuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>(
        [](uint32_t primitive, uint32_t max_vertex_count, uint32_t active_stream_mask, uint32_t topology,
           uint32_t instance_count) {
          return GSState{primitive, max_vertex_count, active_stream_mask, topology, instance_count};
        }
    );
    if (!state)
      return state.takeError();
    if (state->max_vertex_count > 1024 || state->instance_count < 1 || state->instance_count > 32)
      return metadata_error("geometry shader vertex or instance count out of Direct3D's range");
    property.gs_state = *state;
    break;
  }
  case EntryPropertyTag::HSState: {
    auto state =
        r.slice(0, 7).asMappedTuple<const llvm::Function *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, float>(
            [](const llvm::Function *patch_constant_function, uint32_t input_control_point_count,
               uint32_t output_control_point_count, uint32_t domain, uint32_t partitioning, uint32_t output_primitive,
               float max_tessellation_factor) {
              return HSState{
                  patch_constant_function, input_control_point_count, output_control_point_count, domain, partitioning,
                  output_primitive,        max_tessellation_factor
              };
            }
        );
    if (!state)
      return state.takeError();
    if (!state->patch_constant_function || state->patch_constant_function->isDeclaration())
      return metadata_error("hull shader without a patch constant function");
    if (state->input_control_point_count > 32 || state->output_control_point_count > 32)
      return metadata_error("hull shader control point count out of Direct3D's range");
    if (state->domain > 3 || state->partitioning > 4 || state->output_primitive > 4 ||
        std::isnan(state->max_tessellation_factor))
      return metadata_error("hull shader tessellator state out of Direct3D's range");
    property.hs_state = *state;
    break;
  }
  case EntryPropertyTag::DSState: {
    auto state =
        r.slice(0, 2).asMappedTuple<uint32_t, uint32_t>([](uint32_t domain, uint32_t input_control_point_count) {
          return DSState{domain, input_control_point_count};
        });
    if (!state)
      return state.takeError();
    if (state->domain > 3)
      return metadata_error("domain shader domain out of Direct3D's range");
    property.ds_state = *state;
    break;
  }
  default:
    break;
  }
  return property;
}

Expected<EntryPoint> parse_entry_point(MetadataReader r);

Expected<EntryPoint>
parse_entry_point_for(const llvm::Function &function) {
  auto *module = function.getParent();
  if (!module)
    return metadata_error("function is not attached to a module");
  auto *named = module->getNamedMetadata("dx.entryPoints");
  if (!named)
    return metadata_error("dx.entryPoints is missing");
  for (unsigned i = 0; i < named->getNumOperands(); ++i) {
    auto entry = parse_entry_point(MetadataReader::of(named->getOperand(i)));
    if (!entry)
      return entry.takeError();
    if (entry->function == &function)
      return std::move(*entry);
  }
  return metadata_error("function is not an entry point");
}

Expected<EntryPoint>
parse_entry_point(MetadataReader r) {
  r = r.assertOperandCount(5);
  EntryPoint ep;
  auto function = r.operand(0).asFunction();
  if (!function)
    return function.takeError();
  ep.function = *function;

  MetadataReader signatures = r.operand(2);
  if (!signatures.isNull()) {
    auto count = signatures.operandCount();
    if (!count)
      return count.takeError();
    auto inputs = parse_signature(signatures.operand(0));
    if (!inputs)
      return inputs.takeError();
    ep.inputs = std::move(*inputs);
    auto outputs = parse_signature(signatures.operand(1));
    if (!outputs)
      return outputs.takeError();
    ep.outputs = std::move(*outputs);
    if (*count > 2) {
      auto inputs_pc = parse_signature(signatures.operand(2));
      if (!inputs_pc)
        return inputs_pc.takeError();
      ep.patch_constants = std::move(*inputs_pc);
    }
  }

  auto resources = parse_resource_group(r.operand(3));
  if (!resources)
    return resources.takeError();
  ep.resources = std::move(*resources);

  MetadataReader props = r.operand(4);
  if (!props.isNull()) {
    auto prop_count = props.operandCount();
    if (!prop_count)
      return prop_count.takeError();
    for (unsigned i = 0; i + 1 < *prop_count; i += 2) {
      auto tag = props.operand(i).asUint();
      if (!tag)
        return tag.takeError();
      auto property = parse_property(static_cast<EntryPropertyTag>(*tag), props.operand(i + 1));
      if (!property)
        return property.takeError();
      ep.properties.push_back(std::move(*property));
    }
  }
  return ep;
}

Expected<Info>
parse(const Module &mod) {
  Info info;

  auto model = MetadataReader::fromNamed(mod, "dx.shaderModel", 0).asTuple<std::string, uint32_t, uint32_t>();
  if (!model)
    return model.takeError();
  std::tie(info.shader_model.stage, info.shader_model.major, info.shader_model.minor) = *model;

  auto ep_count = MetadataReader::namedOperandCount(mod, "dx.entryPoints");
  if (!ep_count)
    return ep_count.takeError();
  for (unsigned i = 0; i < *ep_count; ++i) {
    auto entry = parse_entry_point(MetadataReader::fromNamed(mod, "dx.entryPoints", i));
    if (!entry)
      return entry.takeError();
    info.entry_points.push_back(std::move(*entry));
  }

  return info;
}

// Holds a module to the types DXIL has, in what its globals and functions use. The converter makes each again in its own
// context, level by level, and LLVM writes an array out element by element when it folds one.
class TypeCheck {
  static constexpr unsigned kMaxDepth = 64;
  static constexpr uint64_t kMaxElements = 1 << 20; // of what memory holds, such as a table
  static constexpr uint64_t kMaxValueElements = 64; // of what an instruction takes or gives, such as a sample

  struct Measure {
    unsigned height = 0;
    uint64_t elements = 1; // scalars in it, an empty one as one
    bool open = false;     // being measured
  };
  DenseMap<Type *, Measure> types_;
  DenseMap<const Constant *, unsigned> constants_;

public:
  // Null when DXIL has no such type.
  const Measure *
  Check(Type *type, unsigned depth = 0) {
    // None of DXIL's types holds itself, through a pointer either.
    if (auto found = types_.find(type); found != types_.end())
      return found->second.open || depth + found->second.height > kMaxDepth ? nullptr : &found->second;
    if (depth > kMaxDepth)
      return nullptr;
    types_[type].open = true;
    Measure measure;
    uint64_t elements = 0;
    for (auto *subtype : type->subtypes()) {
      auto *inner = Check(subtype, depth + 1);
      if (!inner)
        return nullptr;
      measure.height = std::max(measure.height, inner->height + 1);
      elements = std::min(elements + inner->elements, kMaxElements + 1);
    }
    switch (type->getTypeID()) {
    case Type::VoidTyID:
    case Type::LabelTyID:
    case Type::MetadataTyID:
    case Type::FunctionTyID:
    case Type::HalfTyID:
    case Type::FloatTyID:
    case Type::DoubleTyID:
      break;
    case Type::IntegerTyID:
      if (unsigned width = type->getIntegerBitWidth();
          width != 1 && width != 8 && width != 16 && width != 32 && width != 64)
        return nullptr;
      break;
    case Type::PointerTyID:
      if (cast<PointerType>(type)->isOpaque())
        return nullptr;
      break;
    case Type::StructTyID:
      measure.elements = std::max<uint64_t>(elements, 1);
      break;
    case Type::FixedVectorTyID:
      measure.elements = cast<FixedVectorType>(type)->getNumElements();
      if (measure.elements > 4)
        return nullptr;
      break;
    case Type::ArrayTyID:
      if (type->getArrayNumElements() > kMaxElements / elements)
        return nullptr;
      measure.elements = std::max<uint64_t>(elements * type->getArrayNumElements(), 1);
      break;
    default:
      return nullptr;
    }
    if (measure.elements > kMaxElements)
      return nullptr;
    auto &kept = types_[type];
    kept = measure;
    return &kept;
  }

  bool
  CheckValue(Type *type) {
    auto *measure = Check(type);
    return measure && measure->elements <= kMaxValueElements;
  }

  // How deep a constant nests, none when it has a type DXIL doesn't.
  std::optional<unsigned>
  Check(const Constant *constant, unsigned depth = 0) {
    if (auto found = constants_.find(constant); found != constants_.end())
      return depth + found->second > kMaxDepth ? std::nullopt : std::optional(found->second);
    if (depth > kMaxDepth || !Check(constant->getType()))
      return std::nullopt;
    if (auto *gep = dyn_cast<GEPOperator>(constant); gep && !Check(gep->getSourceElementType()))
      return std::nullopt;
    constants_[constant] = 0;
    unsigned height = 0;
    // A global's initializer and a function's body are checked as their own.
    if (!isa<GlobalValue>(constant)) {
      for (auto &operand : constant->operands()) {
        auto *inner = dyn_cast<Constant>(operand);
        if (!inner)
          continue;
        auto below = Check(inner, depth + 1);
        if (!below)
          return std::nullopt;
        height = std::max(height, *below + 1);
      }
    }
    constants_[constant] = height;
    return height;
  }

  bool
  Check(Instruction &instruction) {
    if (!CheckValue(instruction.getType()))
      return false;
    if (auto *alloca = dyn_cast<AllocaInst>(&instruction); alloca && !Check(alloca->getAllocatedType()))
      return false;
    if (auto *gep = dyn_cast<GetElementPtrInst>(&instruction); gep && !Check(gep->getSourceElementType()))
      return false;
    return llvm::all_of(instruction.operands(), [&](Use &operand) {
      auto *constant = dyn_cast<Constant>(operand);
      return CheckValue(operand->getType()) && (!constant || Check(constant));
    });
  }

  bool
  Check(Module &mod) {
    for (auto &global : mod.globals())
      if (!Check(global.getValueType()) || !Check(&global) || (global.hasInitializer() && !Check(global.getInitializer())))
        return false;
    for (auto &function : mod) {
      if (!Check(function.getFunctionType()))
        return false;
      for (auto &block : function)
        for (auto &instruction : block)
          if (!Check(instruction))
            return false;
    }
    return true;
  }
};

// LLVM gives a pointer parameter's attribute its type, and prints any other as if it had one.
static bool
has_attribute_without_type(const Module &mod) {
  auto lacks_type = [](AttributeList attributes) {
    for (auto set : attributes)
      for (auto attribute : set)
        if (attribute.isTypeAttribute() && !attribute.getValueAsType())
          return true;
    return false;
  };
  for (auto &function : mod) {
    if (lacks_type(function.getAttributes()))
      return true;
    for (auto &instruction : instructions(function))
      if (auto call = dyn_cast<CallBase>(&instruction); call && lacks_type(call->getAttributes()))
        return true;
  }
  return false;
}

static Expected<ParsedModule>
parse_bitcode(MemoryBufferRef bitcode) {
  if (auto error = check_bitcode(bitcode.getBuffer()))
    return error;
  auto context = std::make_unique<LLVMContext>();
  // LLVM's own handler ends the process at an error.
  context->setDiagnosticHandlerCallBack([](const DiagnosticInfo &, void *) {});
  auto read = parseBitcodeFile(bitcode, *context);
  if (!read)
    return read.takeError();
  std::unique_ptr<Module> mod = std::move(*read);
  if (has_attribute_without_type(*mod))
    return metadata_error("DXIL module has an attribute without its type");

  std::string msg;
  raw_string_ostream os(msg);
  bool broken_debug_info = false;
  if (verifyModule(*mod, &os, &broken_debug_info))
    return metadata_error("DXIL module is not valid: " + os.str().substr(0, 512));
  if (broken_debug_info)
    StripDebugInfo(*mod);
  if (!TypeCheck().Check(*mod))
    return metadata_error("DXIL module has a type or a constant that DXIL doesn't");

  ParsedModule result;
  auto info = parse(*mod);
  if (!info)
    return info.takeError();
  result.info = std::move(*info);
  result.module = std::move(mod);
  result.context = std::move(context);
  return result;
}

Expected<ParsedModule>
parse_dxil_blob(StringRef blob) {
  auto bitcode = extract_dxil_bitcode(blob);
  if (!bitcode)
    return bitcode.takeError();
  return parse_bitcode(MemoryBufferRef(*bitcode, ""));
}

} // namespace dxmt::dxil
