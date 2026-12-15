#include "DXBCParser/ShaderBinary.h"
#include "dxbc_converter.hpp"
#include "dxbc_instructions.hpp"
#include <algorithm>
#include <deque>
#include <memory>
#include <stack>
#include <unordered_set>

using namespace microsoft;
using namespace dxmt::shader::common;

namespace dxmt::dxbc {

inline ResourceType
to_shader_resource_type(D3D10_SB_RESOURCE_DIMENSION dim) {
  switch (dim) {
  case D3D10_SB_RESOURCE_DIMENSION_UNKNOWN:
  case D3D10_SB_RESOURCE_DIMENSION_BUFFER:
  case D3D11_SB_RESOURCE_DIMENSION_RAW_BUFFER:
  case D3D11_SB_RESOURCE_DIMENSION_STRUCTURED_BUFFER:
    return ResourceType::TextureBuffer;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURE1D:
    return ResourceType::Texture1D;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D:
    return ResourceType::Texture2D;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DMS:
    return ResourceType::Texture2DMultisampled;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D:
    return ResourceType::Texture3D;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURECUBE:
    return ResourceType::TextureCube;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURE1DARRAY:
    return ResourceType::Texture1DArray;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DARRAY:
    return ResourceType::Texture2DArray;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DMSARRAY:
    return ResourceType::Texture2DMultisampledArray;
  case D3D10_SB_RESOURCE_DIMENSION_TEXTURECUBEARRAY:
    return ResourceType::TextureCubeArray;
  }
  assert(0 && "invalid D3D10_SB_RESOURCE_DIMENSION");
  return ResourceType::Texture2D;
};

inline ScalerDataType
to_shader_scaler_type(microsoft::D3D10_SB_RESOURCE_RETURN_TYPE type) {
  switch (type) {

  case microsoft::D3D10_SB_RETURN_TYPE_UNORM:
  case microsoft::D3D10_SB_RETURN_TYPE_SNORM:
  case microsoft::D3D10_SB_RETURN_TYPE_FLOAT:
    return ScalerDataType::Float;
  case microsoft::D3D10_SB_RETURN_TYPE_SINT:
    return ScalerDataType::Int;
  case microsoft::D3D10_SB_RETURN_TYPE_UINT:
    return ScalerDataType::Uint;
  case microsoft::D3D10_SB_RETURN_TYPE_MIXED:
    return ScalerDataType::Uint; // kinda weird but ok
  case microsoft::D3D11_SB_RETURN_TYPE_DOUBLE:
  case microsoft::D3D11_SB_RETURN_TYPE_CONTINUED:
  case microsoft::D3D11_SB_RETURN_TYPE_UNUSED:
    break;
  }
  assert(0 && "invalid D3D10_SB_RESOURCE_RETURN_TYPE");
  return ScalerDataType::Float;
};

// D3D11 has 32 registers of each kind between stages, and a pixel shader 8 render targets.
static bool
declares_valid_register(const D3D10ShaderBinary::COperandBase &op, D3D10_SB_TOKENIZED_PROGRAM_TYPE shader_type) {
  switch (op.m_Type) {
  case D3D10_SB_OPERAND_TYPE_INPUT:
  case D3D10_SB_OPERAND_TYPE_OUTPUT:
  case D3D11_SB_OPERAND_TYPE_INPUT_CONTROL_POINT:
  case D3D11_SB_OPERAND_TYPE_OUTPUT_CONTROL_POINT:
  case D3D11_SB_OPERAND_TYPE_INPUT_PATCH_CONSTANT:
    break;
  default:
    // What isn't a register, such as a depth output, has no index.
    return !op.m_IndexDimension;
  }
  const bool render_target = shader_type == D3D10_SB_PIXEL_SHADER && op.m_Type == D3D10_SB_OPERAND_TYPE_OUTPUT;
  const uint32_t limit = render_target ? 8 : 32;
  const uint32_t dimensions = op.m_IndexDimension;
  if (!dimensions || dimensions > 2)
    return false;
  for (uint32_t i = 0; i < dimensions; i++) {
    if (op.m_IndexType[i] != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
      return false;
    // The first of two is a control point count.
    if (op.m_Index[i].m_RegIndex >= limit + (i + 1 < dimensions))
      return false;
  }
  return true;
}

// D3D11's limits on what a program declares.
constexpr uint32_t kMaxTemps = 4096;
constexpr uint32_t kMaxControlPoints = 32;
constexpr uint32_t kMaxGeometryVertices = 1024;
constexpr uint32_t kMaxGeometryInstances = 32;
// Shader model 4's limit. 5 has none, but each instruction takes the converter some 20 KB.
constexpr uint32_t kMaxInstructions = 65536;
// Each phase of a hull shader declares its registers again.
constexpr uint32_t kMaxRegisterDeclarations = 4096;
// What copying functions into their callers may add, in bytes.
constexpr size_t kMaxInlinedSize = 16 << 20;
// D3D11 allows calls to nest this deep, and none to reach themselves.
constexpr int kMaxCallDepth = 32;

using FunctionEntries = std::map<uint32_t, BasicBlock *>;

static bool
calls_end(const FunctionEntries &entries, uint32_t func_id, int depth, std::unordered_map<uint32_t, bool> &ends) {
  auto entry = entries.find(func_id);
  if (entry == entries.end() || depth > kMaxCallDepth)
    return false;
  if (auto [known, first] = ends.insert({func_id, false}); !first)
    return known->second;

  std::unordered_set<BasicBlock *> visited;
  std::stack<BasicBlock *> to_visit;
  std::unordered_set<uint32_t> callees;
  auto visit = [&](BasicBlock *block) {
    if (visited.insert(block).second)
      to_visit.push(block);
  };
  visit(entry->second);
  while (!to_visit.empty()) {
    auto block = to_visit.top();
    to_visit.pop();
    std::visit(
        patterns{
            [](BasicBlockUndefined &) {},
            [](BasicBlockReturn &) {},
            [&](BasicBlockUnconditionalBranch &uncond) { visit(uncond.target); },
            [&](BasicBlockConditionalBranch &cond) {
              visit(cond.true_branch);
              visit(cond.false_branch);
            },
            [&](BasicBlockSwitch &swc) {
              visit(swc.case_default);
              for (auto &[_, case_block] : swc.cases)
                visit(case_block);
            },
            [&](BasicBlockInstanceBarrier &instance) {
              visit(instance.active);
              visit(instance.sync);
            },
            [&](BasicBlockCall &call) {
              callees.insert(call.func_id);
              visit(call.return_point);
            },
        },
        block->target
    );
  }
  for (auto callee : callees) {
    if (!calls_end(entries, callee, depth + 1, ends))
      return false;
  }
  return ends[func_id] = true;
}

// The converter has a value for these in some stages alone, and an input by vertex has one index more.
static bool
stage_has_operand(D3D10_SB_TOKENIZED_PROGRAM_TYPE stage, D3D10_SB_OPERAND_TYPE type, unsigned dimension) {
  const bool hull = stage == D3D11_SB_HULL_SHADER, domain = stage == D3D11_SB_DOMAIN_SHADER,
             geometry = stage == D3D10_SB_GEOMETRY_SHADER, pixel = stage == D3D10_SB_PIXEL_SHADER,
             compute = stage == D3D11_SB_COMPUTE_SHADER;
  switch (type) {
  case D3D10_SB_OPERAND_TYPE_INPUT:
    return dimension == 2 ? hull || geometry : stage == D3D10_SB_VERTEX_SHADER || pixel;
  case D3D11_SB_OPERAND_TYPE_INPUT_CONTROL_POINT:
  case D3D11_SB_OPERAND_TYPE_INPUT_PATCH_CONSTANT:
    return hull || domain;
  case D3D11_SB_OPERAND_TYPE_OUTPUT_CONTROL_POINT:
  case D3D11_SB_OPERAND_TYPE_OUTPUT_CONTROL_POINT_ID:
  case D3D11_SB_OPERAND_TYPE_INPUT_FORK_INSTANCE_ID:
  case D3D11_SB_OPERAND_TYPE_INPUT_JOIN_INSTANCE_ID:
    return hull;
  case D3D11_SB_OPERAND_TYPE_INPUT_DOMAIN_POINT:
    return domain;
  case D3D10_SB_OPERAND_TYPE_INPUT_PRIMITIVEID:
    return hull || domain || geometry;
  case D3D11_SB_OPERAND_TYPE_INPUT_GS_INSTANCE_ID:
    return geometry;
  case D3D10_SB_OPERAND_TYPE_OUTPUT:
    return !compute;
  case D3D10_SB_OPERAND_TYPE_OUTPUT_DEPTH:
  case D3D11_SB_OPERAND_TYPE_OUTPUT_DEPTH_GREATER_EQUAL:
  case D3D11_SB_OPERAND_TYPE_OUTPUT_DEPTH_LESS_EQUAL:
  case D3D10_SB_OPERAND_TYPE_OUTPUT_COVERAGE_MASK:
  case D3D11_SB_OPERAND_TYPE_OUTPUT_STENCIL_REF:
  case D3D11_SB_OPERAND_TYPE_INPUT_COVERAGE_MASK:
    return pixel;
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID:
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_GROUP_ID:
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID_IN_GROUP:
  case D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID_IN_GROUP_FLATTENED:
    return compute;
  default:
    return true;
  }
}

// The converter keeps an array for each of these, and only for the declared ones.
static bool
uses_declared_registers(
    const D3D10ShaderBinary::CInstruction &Inst, D3D10_SB_TOKENIZED_PROGRAM_TYPE stage, const ShaderInfo &shader_info,
    uint32_t phase
) {
  auto &indexable_temps = phase == ~0u ? shader_info.indexableTempRegisterCounts
                                       : shader_info.phases[phase].indexableTempRegisterCounts;
  for (unsigned i = 0; i < Inst.NumOperands(); i++) {
    auto &O = Inst.Operand(i);
    if (!stage_has_operand(stage, O.OperandType(), O.OperandIndexDimension()))
      return false;
    switch (O.OperandType()) {
    case D3D10_SB_OPERAND_TYPE_TEMP:
      if (O.RegIndex(0) >= kMaxTemps)
        return false;
      break;
    case D3D10_SB_OPERAND_TYPE_INDEXABLE_TEMP:
      if (!indexable_temps.contains(O.RegIndex(0)))
        return false;
      break;
    case D3D11_SB_OPERAND_TYPE_THREAD_GROUP_SHARED_MEMORY:
      if (!shader_info.tgsmMap.contains(O.RegIndex(0)))
        return false;
      break;
    case D3D10_SB_OPERAND_TYPE_IMMEDIATE_CONSTANT_BUFFER:
      if (shader_info.immConstantBufferData.empty())
        return false;
      break;
    default:
      break;
    }
    for (unsigned dim = 0; dim < O.OperandIndexDimension(); dim++) {
      auto type = O.OperandIndexType(dim);
      if (type != D3D10_SB_OPERAND_INDEX_RELATIVE && type != D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE)
        continue;
      auto *index = O.OperandIndex(dim);
      if (!stage_has_operand(stage, index->m_RelRegType, 0) ||
          (index->m_RelRegType == D3D10_SB_OPERAND_TYPE_TEMP && index->m_RelIndex >= kMaxTemps) ||
          (index->m_RelRegType == D3D10_SB_OPERAND_TYPE_INDEXABLE_TEMP && !indexable_temps.contains(index->m_RelIndex)))
        return false;
    }
  }
  return true;
}

// Returns no blocks for a program it refuses, and why.
std::vector<std::unique_ptr<BasicBlock>>
read_control_flow(
    D3D10ShaderBinary::CShaderCodeParser &Parser, SM50ShaderInternal *sm50_shader, CSignatureParser &inputParser,
    CSignatureParser5 &outputParser, const char *&refusal
) {
  using namespace air;

  auto refuse = [&](const char *why) -> std::vector<std::unique_ptr<BasicBlock>> {
    refusal = why;
    return {};
  };

  std::vector<std::unique_ptr<BasicBlock>> all_bb;

  FunctionEntries func_entries;

  // What follows a jump is never reached. Each such stretch has its own block, as a switch or call in one is kept by block.
  std::deque<BasicBlock> dead_bbs;
  auto dead_bb = [&]() -> BasicBlock * { return &dead_bbs.emplace_back("voidbb"); };

  auto fresh_bb = [&](const char *name) -> BasicBlock * {
    all_bb.push_back(std::make_unique<BasicBlock>(name));
    return all_bb.back().get();
  };

  BasicBlock *bb_current;
  uint32_t phase = ~0u;
  uint32_t register_declarations = 0;
  uint32_t instructions = 0;
  std::stack<BasicBlock *> bb_endif;
  std::stack<BasicBlock *> bb_continue_target;
  std::stack<BasicBlock *> bb_break_target;
  std::stack<BasicBlock *> switch_ctx;
  std::stack<BasicBlock *> instance_ctx;
  auto current_switch = [&]() {
    return switch_ctx.empty() ? nullptr : std::get_if<BasicBlockSwitch>(&switch_ctx.top()->target);
  };
  auto current_instance = [&]() {
    return instance_ctx.empty() ? nullptr : std::get_if<BasicBlockInstanceBarrier>(&instance_ctx.top()->target);
  };

  BasicBlock *func_return_point = nullptr;
  std::vector<BasicBlock *> call_targets;

  bb_current = fresh_bb("entrybb");

  auto bb_return = fresh_bb("returnbb");
  bb_return->target = BasicBlockReturn{};

  bool sm_ver_5_1_ = Parser.ShaderMajorVersion() == 5 && Parser.ShaderMinorVersion() >= 1;
  auto &shader_info = sm50_shader->shader_info;
  auto &func_signature = sm50_shader->func_signature;

  if (Parser.Malformed())
    return refuse("a program length that doesn't fit its chunk");
  while (!Parser.EndOfShader()) {
    if (++instructions > kMaxInstructions)
      return refuse("more than 65536 instructions");
    D3D10ShaderBinary::CInstruction Inst;
    Parser.ParseInstruction(&Inst);
    if (Parser.Malformed())
      return refuse("an instruction that doesn't fit the program");
    if (Inst.m_OpClass != D3D10ShaderBinary::D3D10_SB_DCL_OP &&
        !uses_declared_registers(Inst, sm50_shader->shader_type, shader_info, phase))
      return refuse("an operand its stage doesn't have, or a register past the last one or not declared");

    switch (Inst.OpCode()) {

    case D3D10_SB_OPCODE_IF: {
      auto if_true = fresh_bb("if_true");
      auto end_if = fresh_bb("end_if");
      bb_endif.push(end_if);
      bb_current->target = BasicBlockConditionalBranch{readCondition(Inst, 0, phase), if_true, end_if};
      bb_current = if_true;
      break;
    }
    case D3D10_SB_OPCODE_ELSE: {
      if (bb_endif.empty())
        return refuse("else without if");
      auto end_if = fresh_bb("end_if");

      bb_current->target = BasicBlockUnconditionalBranch{end_if};
      bb_current = bb_endif.top();
      bb_endif.pop();

      bb_current->debug_name = "if_alternative"; // previously it is `end_if`
      bb_endif.push(end_if);
      break;
    }
    case D3D10_SB_OPCODE_ENDIF: {
      if (bb_endif.empty())
        return refuse("endif without if");
      bb_current->target = BasicBlockUnconditionalBranch{bb_endif.top()};
      bb_current = bb_endif.top();
      bb_endif.pop();
      break;
    }

    case D3D10_SB_OPCODE_LOOP: {
      auto loop_entrance = fresh_bb("loop_entrance");
      auto end_loop = fresh_bb("end_loop");
      bb_continue_target.push(loop_entrance);
      bb_break_target.push(end_loop);

      bb_current->target = BasicBlockUnconditionalBranch{loop_entrance};
      bb_current = loop_entrance;
      break;
    }
    case D3D10_SB_OPCODE_ENDLOOP: {
      if (bb_continue_target.empty() || bb_break_target.empty())
        return refuse("endloop without loop");
      bb_current->target = BasicBlockUnconditionalBranch{bb_continue_target.top()};
      bb_current = bb_break_target.top();
      bb_continue_target.pop();
      bb_break_target.pop();
      break;
    }
    case D3D10_SB_OPCODE_BREAK: {
      if (bb_break_target.empty())
        return refuse("break outside a loop or switch");
      bb_current->target = BasicBlockUnconditionalBranch{bb_break_target.top()};
      bb_current = dead_bb();
      break;
    }
    case D3D10_SB_OPCODE_CONTINUE: {
      if (bb_continue_target.empty())
        return refuse("continue outside a loop");
      bb_current->target = BasicBlockUnconditionalBranch{bb_continue_target.top()};
      bb_current = dead_bb();
      break;
    }
    case D3D10_SB_OPCODE_BREAKC: {
      if (bb_break_target.empty())
        return refuse("breakc outside a loop or switch");
      auto after_breakc = fresh_bb("after_breakc");
      bb_current->target =
          BasicBlockConditionalBranch{readCondition(Inst, 0, phase), bb_break_target.top(), after_breakc};
      bb_current = after_breakc;
      break;
    }
    case D3D10_SB_OPCODE_CONTINUEC: {
      if (bb_continue_target.empty())
        return refuse("continuec outside a loop");
      auto after_continuec = fresh_bb("after_continuec");
      bb_current->target =
          BasicBlockConditionalBranch{readCondition(Inst, 0, phase), bb_continue_target.top(), after_continuec};
      bb_current = after_continuec;
      break;
    }
    case D3D10_SB_OPCODE_SWITCH: {
      auto end_switch = fresh_bb("end_switch");
      bb_break_target.push(end_switch);

      bb_current->target =
          BasicBlockSwitch{readSrcOperand(Inst.Operand(0), phase, OperandDataType::Integer), {}, end_switch};
      switch_ctx.push(bb_current);
      bb_current = dead_bb();
      break;
    }

    case D3D10_SB_OPCODE_CASE: {
      auto current = current_switch();
      if (!current)
        return refuse("case outside a switch");
      auto case_body = fresh_bb("switch_case");

      const D3D10ShaderBinary::COperandBase &O = Inst.m_Operands[0];
      DXASSERT_DXBC(O.m_Type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32 && O.m_NumComponents == D3D10_SB_OPERAND_1_COMPONENT);
      uint32_t case_value = O.m_Value[0];

      current->cases.insert({case_value, case_body});
      bb_current->target = BasicBlockUnconditionalBranch{case_body};
      bb_current = case_body;
      break;
    }
    case D3D10_SB_OPCODE_DEFAULT: {
      auto current = current_switch();
      if (!current)
        return refuse("default outside a switch");
      auto case_default = fresh_bb("case_default");

      current->case_default = case_default;
      bb_current->target = BasicBlockUnconditionalBranch{case_default};
      bb_current = case_default;
      break;
    }
    case D3D10_SB_OPCODE_ENDSWITCH: {
      if (switch_ctx.empty() || bb_break_target.empty())
        return refuse("endswitch without switch");
      bb_current->target = BasicBlockUnconditionalBranch{bb_break_target.top()};
      bb_current = bb_break_target.top();
      bb_break_target.pop();
      switch_ctx.pop();
      break;
    }

    case D3D10_SB_OPCODE_RET: {
      auto instance = current_instance();
      auto ret_target = func_return_point ? func_return_point : instance ? instance->sync : bb_return;
      bb_current->target = BasicBlockUnconditionalBranch{ret_target};
      bb_current = dead_bb();
      if (bb_break_target.empty() && bb_endif.empty()) {
        // top-level return
        if (func_return_point) {
          func_return_point = nullptr;
        } else if (!instance_ctx.empty()) {
          // in hull shader, RET is effective for current phase only and we intend to continue execution
          bb_current = ret_target;
          instance_ctx.pop();
        }
      }
      break;
    }
    case D3D10_SB_OPCODE_RETC: {
      auto instance = current_instance();
      auto ret_target = func_return_point ? func_return_point : instance ? instance->sync : bb_return;
      auto after_retc = fresh_bb("after_retc");
      bb_current->target = BasicBlockConditionalBranch{readCondition(Inst, 0, phase), ret_target, after_retc};
      bb_current = after_retc;
      break;
    }

    case D3D10_SB_OPCODE_DISCARD: {
      auto fulfilled_ = fresh_bb("discard_fulfilled");
      auto otherwise_ = fresh_bb("discard_otherwise");
      bb_current->target = BasicBlockConditionalBranch{readCondition(Inst, 0, phase), fulfilled_, otherwise_};
      fulfilled_->target = BasicBlockUnconditionalBranch{otherwise_};
      fulfilled_->instructions.push_back(InstPixelDiscard{});
      bb_current = otherwise_;
      break;
    }

    case D3D11_SB_OPCODE_HS_CONTROL_POINT_PHASE: {
      if (sm50_shader->shader_type != D3D11_SB_HULL_SHADER)
        return refuse("a hull shader phase in another stage");
      shader_info.no_control_point_phase_passthrough = true;
      auto control_point_active = fresh_bb("control_point_active");
      auto control_point_end = fresh_bb("control_point_end");
      control_point_end->instructions.push_back(InstSync{
          .uav_boundary = InstSync::UAVBoundary::none,
          .tgsm_memory_barrier = true,
          .tgsm_execution_barrier = true,
      });

      auto instance_count = sm50_shader->output_control_point_count;
      bb_current->target = BasicBlockInstanceBarrier{instance_count, control_point_active, control_point_end};
      instance_ctx.push(bb_current);
      bb_current = control_point_active;
      break;
    }

    case D3D11_SB_OPCODE_HS_JOIN_PHASE:
    case D3D11_SB_OPCODE_HS_FORK_PHASE: {
      if (sm50_shader->shader_type != D3D11_SB_HULL_SHADER)
        return refuse("a hull shader phase in another stage");
      phase++;
      shader_info.phases.push_back(PhaseInfo{});

      auto fork_join_active = fresh_bb("fork_join_active");
      auto fork_join_end = fresh_bb("fork_join_end");
      fork_join_end->instructions.push_back(InstSync{
          .uav_boundary = InstSync::UAVBoundary::none,
          .tgsm_memory_barrier = true,
          .tgsm_execution_barrier = true,
      });

      bb_current->target = BasicBlockInstanceBarrier{1, fork_join_active, fork_join_end};
      instance_ctx.push(bb_current);
      bb_current = fork_join_active;
      break;
    }
    case D3D11_SB_OPCODE_DCL_HS_JOIN_PHASE_INSTANCE_COUNT:
    case D3D11_SB_OPCODE_DCL_HS_FORK_PHASE_INSTANCE_COUNT: {
      auto instance = current_instance();
      if (!instance)
        return refuse("an instance count outside a fork or join phase");
      instance->instance_count = Inst.m_HSForkPhaseInstanceCountDecl.InstanceCount;
      sm50_shader->hull_maximum_threads_per_patch =
          std::max(sm50_shader->hull_maximum_threads_per_patch, Inst.m_HSForkPhaseInstanceCountDecl.InstanceCount);
      break;
    }
    case D3D10_SB_OPCODE_LABEL: {
      auto func_body = fresh_bb("func_body");
      auto func_end = fresh_bb("func_end");
      func_end->target = BasicBlockReturn{};
      auto func_id = Inst.m_Operands[0].m_Index[0].m_RegIndex;
      func_entries[func_id] = func_body;
      func_return_point = func_end;
      bb_current = func_body;
      break;
    }
    case D3D10_SB_OPCODE_CALL: {
      auto after_call = fresh_bb("after_call");
      auto func_id = Inst.m_Operands[0].m_Index[0].m_RegIndex;
      bb_current->target = BasicBlockCall{func_id, after_call};
      call_targets.push_back(bb_current);
      bb_current = after_call;
      break;
    }
    case D3D10_SB_OPCODE_CALLC: {
      auto if_true = fresh_bb("if_true");
      auto after_callc = fresh_bb("after_callc");
      bb_current->target = BasicBlockConditionalBranch{readCondition(Inst, 0, phase), if_true, after_callc};
      auto func_id = Inst.m_Operands[1].m_Index[0].m_RegIndex;
      if_true->target = BasicBlockCall{func_id, after_callc};
      call_targets.push_back(if_true);
      bb_current = after_callc;
      break;
    }

    case D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER: {
      unsigned RangeID = Inst.m_Operands[0].m_Index[0].m_RegIndex;
      unsigned CBufferSize = Inst.m_ConstantBufferDecl.Size;
      unsigned LB, RangeSize;
      switch (Inst.m_Operands[0].m_IndexDimension) {
      case D3D10_SB_OPERAND_INDEX_2D: // SM 5.0-
        LB = RangeID;
        RangeSize = 1;
        break;
      case D3D10_SB_OPERAND_INDEX_3D: // SM 5.1
        LB = Inst.m_Operands[0].m_Index[1].m_RegIndex;
        RangeSize = Inst.m_Operands[0].m_Index[2].m_RegIndex != UINT_MAX
                        ? Inst.m_Operands[0].m_Index[2].m_RegIndex - LB + 1
                        : UINT_MAX;
        break;
      default:
        return refuse("a constant buffer declared without its register");
      }
      shader_info.cbufferMap[RangeID] = {
          .range =
              {.range_id = RangeID, .lower_bound = LB, .size = RangeSize, .space = Inst.m_ConstantBufferDecl.Space},
          .size_in_vec4 = CBufferSize,
          .arg_index = 0, // set it later
      };
      break;
    }
    case D3D10_SB_OPCODE_DCL_SAMPLER: {
      // Root signature bindings.
      unsigned RangeID = Inst.m_Operands[0].m_Index[0].m_RegIndex;
      unsigned LB, RangeSize;
      switch (Inst.m_Operands[0].m_IndexDimension) {
      case D3D10_SB_OPERAND_INDEX_1D: // SM 5.0-
        LB = RangeID;
        RangeSize = 1;
        break;
      case D3D10_SB_OPERAND_INDEX_3D: // SM 5.1
        LB = Inst.m_Operands[0].m_Index[1].m_RegIndex;
        RangeSize = Inst.m_Operands[0].m_Index[2].m_RegIndex != UINT_MAX
                        ? Inst.m_Operands[0].m_Index[2].m_RegIndex - LB + 1
                        : UINT_MAX;
        break;
      default:
        return refuse("a sampler declared without its register");
      }
      shader_info.samplerMap[RangeID] = {
          .range = {.range_id = RangeID, .lower_bound = LB, .size = RangeSize, .space = Inst.m_SamplerDecl.Space},
          // set them later,
          .arg_index = 0,
          .arg_cube_index = 0,
          .arg_metadata_index = 0,
      };
      // FIXME: SamplerMode ignored?
      break;
    }
    case D3D10_SB_OPCODE_DCL_RESOURCE:
    case D3D11_SB_OPCODE_DCL_RESOURCE_RAW:
    case D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED: {
      // Root signature bindings.
      unsigned RangeID = Inst.m_Operands[0].m_Index[0].m_RegIndex;
      unsigned LB, RangeSize;
      if (sm_ver_5_1_) {
        LB = Inst.m_Operands[0].m_Index[1].m_RegIndex;
        RangeSize = Inst.m_Operands[0].m_Index[2].m_RegIndex != UINT_MAX
                        ? Inst.m_Operands[0].m_Index[2].m_RegIndex - LB + 1
                        : UINT_MAX;
      } else {
        LB = RangeID;
        RangeSize = 1;
      }
      ShaderResourceViewInfo srv;
      srv.range = {
          .range_id = RangeID,
          .lower_bound = LB,
          .size = RangeSize,
          .space = 0,
      };
      switch (Inst.OpCode()) {
      case D3D10_SB_OPCODE_DCL_RESOURCE: {
        srv.range.space = (Inst.m_ResourceDecl.Space);
        srv.resource_type = to_shader_resource_type(Inst.m_ResourceDecl.Dimension);
        srv.scaler_type = to_shader_scaler_type(Inst.m_ResourceDecl.ReturnType[0]);
        srv.structure_stride = -1;
        // Inst.m_ResourceDecl.SampleCount
        break;
      }
      case D3D11_SB_OPCODE_DCL_RESOURCE_RAW: {
        srv.resource_type = ResourceType::NonApplicable;
        srv.range.space = Inst.m_RawSRVDecl.Space;
        srv.scaler_type = ScalerDataType::Uint;
        srv.structure_stride = 0;
        break;
      }
      case D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED: {
        srv.resource_type = ResourceType::NonApplicable;
        srv.range.space = (Inst.m_StructuredSRVDecl.Space);
        srv.scaler_type = ScalerDataType::Uint;
        srv.structure_stride = Inst.m_StructuredSRVDecl.ByteStride;
        break;
      }
      default:;
      }

      // Instructions read before the declaration have set these.
      auto &declared = shader_info.srvMap[RangeID];
      srv.read = declared.read;
      srv.sampled = declared.sampled;
      srv.compared = declared.compared;
      declared = srv;

      break;
    }
    case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED:
    case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_RAW:
    case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED: {
      // Root signature bindings.
      unsigned RangeID = Inst.m_Operands[0].m_Index[0].m_RegIndex;
      unsigned LB, RangeSize;
      if (sm_ver_5_1_) {
        LB = Inst.m_Operands[0].m_Index[1].m_RegIndex;
        RangeSize = Inst.m_Operands[0].m_Index[2].m_RegIndex != UINT_MAX
                        ? Inst.m_Operands[0].m_Index[2].m_RegIndex - LB + 1
                        : UINT_MAX;
      } else {
        LB = RangeID;
        RangeSize = 1;
      }

      UnorderedAccessViewInfo uav;
      uav.range = {
          .range_id = RangeID,
          .lower_bound = LB,
          .size = RangeSize,
          .space = 0,
      };
      unsigned Flags = 0;
      switch (Inst.OpCode()) {
      case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED: {
        uav.range.space = (Inst.m_TypedUAVDecl.Space);
        Flags = Inst.m_TypedUAVDecl.Flags;
        uav.resource_type = to_shader_resource_type(Inst.m_TypedUAVDecl.Dimension);
        uav.scaler_type = to_shader_scaler_type(Inst.m_TypedUAVDecl.ReturnType[0]);
        uav.structure_stride = -1;
        break;
      }
      case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_RAW: {
        uav.range.space = (Inst.m_RawUAVDecl.Space);
        uav.resource_type = ResourceType::NonApplicable;
        Flags = Inst.m_RawUAVDecl.Flags;
        uav.scaler_type = ScalerDataType::Uint;
        uav.structure_stride = 0;
        break;
      }
      case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED: {
        uav.range.space = (Inst.m_StructuredUAVDecl.Space);
        uav.resource_type = ResourceType::NonApplicable;
        Flags = Inst.m_StructuredUAVDecl.Flags;
        uav.scaler_type = ScalerDataType::Uint;
        uav.structure_stride = Inst.m_StructuredUAVDecl.ByteStride;
        break;
      }
      default:;
      }

      uav.global_coherent = ((Flags & D3D11_SB_GLOBALLY_COHERENT_ACCESS) != 0);
      uav.rasterizer_order = ((Flags & D3D11_SB_RASTERIZER_ORDERED_ACCESS) != 0);

      auto &declared = shader_info.uavMap[RangeID];
      uav.read = declared.read;
      uav.written = declared.written;
      uav.with_counter = declared.with_counter;
      declared = uav;
      break;
    }
    case D3D10_SB_OPCODE_DCL_TEMPS: {
      if (Inst.m_TempsDecl.NumTemps > kMaxTemps)
        return refuse("more than 4096 temporaries");
      auto &temps = phase != ~0u ? shader_info.phases[phase].tempRegisterCount : shader_info.tempRegisterCount;
      temps = std::max<uint32_t>(temps, Inst.m_TempsDecl.NumTemps);
      break;
    }
    case D3D10_SB_OPCODE_DCL_INDEXABLE_TEMP: {
      if (Inst.m_IndexableTempDecl.NumRegisters > kMaxTemps)
        return refuse("more than 4096 registers in an indexable temporary");
      if (phase != ~0u) {
        assert(shader_info.phases.size() > phase);
        shader_info.phases[phase].indexableTempRegisterCounts[Inst.m_IndexableTempDecl.IndexableTempNumber] =
            std::make_pair(Inst.m_IndexableTempDecl.NumRegisters, Inst.m_IndexableTempDecl.Mask >> 4);
        break;
      }
      shader_info.indexableTempRegisterCounts[Inst.m_IndexableTempDecl.IndexableTempNumber] =
          std::make_pair(Inst.m_IndexableTempDecl.NumRegisters, Inst.m_IndexableTempDecl.Mask >> 4);
      break;
    }
    case D3D11_SB_OPCODE_DCL_THREAD_GROUP: {
      if (!valid_thread_group(Inst.m_ThreadGroupDecl.x, Inst.m_ThreadGroupDecl.y, Inst.m_ThreadGroupDecl.z))
        return refuse("a thread group past D3D11's limits");
      sm50_shader->threadgroup_size[0] = Inst.m_ThreadGroupDecl.x;
      sm50_shader->threadgroup_size[1] = Inst.m_ThreadGroupDecl.y;
      sm50_shader->threadgroup_size[2] = Inst.m_ThreadGroupDecl.z;
      func_signature.UseMaxWorkgroupSize(
          Inst.m_ThreadGroupDecl.x * Inst.m_ThreadGroupDecl.y * Inst.m_ThreadGroupDecl.z
      );
      break;
    }
    case D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_RAW:
    case D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_STRUCTURED: {
      ThreadgroupBufferInfo tgsm;
      if (Inst.OpCode() == D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_RAW) {
        tgsm.stride = 0;
        tgsm.size = Inst.m_RawTGSMDecl.ByteCount;
        tgsm.size_in_uint = tgsm.size / 4;
        tgsm.structured = false;
        if (!valid_group_memory(1, Inst.m_RawTGSMDecl.ByteCount))
          return refuse("more group memory than D3D11's limit");
      } else {
        tgsm.stride = Inst.m_StructuredTGSMDecl.StructByteStride;
        tgsm.size = Inst.m_StructuredTGSMDecl.StructCount;
        tgsm.size_in_uint = tgsm.stride * tgsm.size / 4;
        tgsm.structured = true;
        if (tgsm.stride & 3 || !valid_group_memory(tgsm.stride, tgsm.size))
          return refuse("more group memory than D3D11's limit");
      }

      shader_info.tgsmMap[Inst.m_Operands[0].m_Index[0].m_RegIndex] = tgsm;
      break;
    }
    case D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS: {
      if (Inst.m_GlobalFlagsDecl.Flags & D3D11_SB_GLOBAL_FLAG_FORCE_EARLY_DEPTH_STENCIL) {
        func_signature.UseEarlyFragmentTests();
      }
      if (Inst.m_GlobalFlagsDecl.Flags & D3D11_1_SB_GLOBAL_FLAG_SKIP_OPTIMIZATION) {
        shader_info.skipOptimization = true;
      }
      if (Inst.m_GlobalFlagsDecl.Flags & D3D10_SB_GLOBAL_FLAG_REFACTORING_ALLOWED) {
        shader_info.refactoringAllowed = true;
      }
      break;
    }
    case D3D10_SB_OPCODE_DCL_INPUT_SIV:
    case D3D10_SB_OPCODE_DCL_INPUT_SGV:
    case D3D10_SB_OPCODE_DCL_INPUT:
    case D3D10_SB_OPCODE_DCL_INPUT_PS_SIV:
    case D3D10_SB_OPCODE_DCL_INPUT_PS_SGV:
    case D3D10_SB_OPCODE_DCL_INPUT_PS:
    case D3D10_SB_OPCODE_DCL_OUTPUT_SGV:
    case D3D10_SB_OPCODE_DCL_OUTPUT_SIV:
    case D3D10_SB_OPCODE_DCL_OUTPUT: {
      if (!declares_valid_register(Inst.m_Operands[0], sm50_shader->shader_type))
        return refuse("a declared register past the last one, or an index on something else");
      if (++register_declarations > kMaxRegisterDeclarations)
        return refuse("more than 4096 register declarations");
      handle_signature(inputParser, outputParser, Inst, sm50_shader, phase);
      break;
    }
    case D3D10_SB_OPCODE_CUSTOMDATA: {
      if (Inst.m_CustomData.Type == D3D10_SB_CUSTOMDATA_DCL_IMMEDIATE_CONSTANT_BUFFER) {
        // must be list of 4-tuples
        unsigned size_in_vec4 = Inst.m_CustomData.DataSizeInBytes >> 4;
        DXASSERT_DXBC(Inst.m_CustomData.DataSizeInBytes == size_in_vec4 * 16);
        shader_info.immConstantBufferData.assign(
            (std::array<uint32_t, 4> *)Inst.m_CustomData.pData,
            ((std::array<uint32_t, 4> *)Inst.m_CustomData.pData) + size_in_vec4
        );
      }
      break;
    }
    case D3D10_SB_OPCODE_DCL_INDEX_RANGE:
      break; // ignore, and it turns out backend compiler can handle alloca
    case D3D10_SB_OPCODE_DCL_GS_INPUT_PRIMITIVE:
      sm50_shader->gs_input_primitive = Inst.m_InputPrimitiveDecl.Primitive;
      break;
    case D3D10_SB_OPCODE_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY:
      sm50_shader->gs_output_topology = Inst.m_OutputTopologyDecl.Topology;
      break;
    case D3D10_SB_OPCODE_DCL_MAX_OUTPUT_VERTEX_COUNT:
      if (Inst.m_GSMaxOutputVertexCountDecl.MaxOutputVertexCount > kMaxGeometryVertices)
        return refuse("more than 1024 vertices from a geometry shader");
      sm50_shader->gs_max_vertex_output = Inst.m_GSMaxOutputVertexCountDecl.MaxOutputVertexCount;
      break;
    case D3D11_SB_OPCODE_DCL_GS_INSTANCE_COUNT:
      if (!Inst.m_GSInstanceCountDecl.InstanceCount || Inst.m_GSInstanceCountDecl.InstanceCount > kMaxGeometryInstances)
        return refuse("no geometry shader instances, or more than 32");
      sm50_shader->gs_instance_count = Inst.m_GSInstanceCountDecl.InstanceCount;
      break;
    case D3D11_SB_OPCODE_DCL_STREAM:
    case D3D11_SB_OPCODE_DCL_INTERFACE:
    case D3D11_SB_OPCODE_DCL_FUNCTION_TABLE:
    case D3D11_SB_OPCODE_DCL_FUNCTION_BODY:
    case D3D11_SB_OPCODE_HS_DECLS:
      // ignore atm
      break;
    case D3D11_SB_OPCODE_DCL_TESS_PARTITIONING: {
      sm50_shader->tessellation_partition = Inst.m_TessellatorPartitioningDecl.TessellatorPartitioning;
      break;
    }
    case D3D11_SB_OPCODE_DCL_TESS_OUTPUT_PRIMITIVE: {
      sm50_shader->tessellator_output_primitive = Inst.m_TessellatorOutputPrimitiveDecl.TessellatorOutputPrimitive;
      break;
    }
    case D3D11_SB_OPCODE_DCL_INPUT_CONTROL_POINT_COUNT: {
      sm50_shader->input_control_point_count = Inst.m_InputControlPointCountDecl.InputControlPointCount;
      sm50_shader->hull_maximum_threads_per_patch = std::max(
          sm50_shader->hull_maximum_threads_per_patch, Inst.m_InputControlPointCountDecl.InputControlPointCount
      );
      break;
    }
    case D3D11_SB_OPCODE_DCL_OUTPUT_CONTROL_POINT_COUNT: {
      sm50_shader->output_control_point_count = Inst.m_OutputControlPointCountDecl.OutputControlPointCount;
      sm50_shader->hull_maximum_threads_per_patch = std::max(
          sm50_shader->hull_maximum_threads_per_patch, Inst.m_OutputControlPointCountDecl.OutputControlPointCount
      );
      break;
    }
    case D3D11_SB_OPCODE_DCL_TESS_DOMAIN: {
      sm50_shader->tessellation_domain = Inst.m_TessellatorDomainDecl.TessellatorDomain;
      break;
    }
    case D3D11_SB_OPCODE_DCL_HS_MAX_TESSFACTOR: {
      auto factor = Inst.m_HSMaxTessFactorDecl.MaxTessFactor;
      sm50_shader->max_tesselation_factor = factor > 1.0f ? std::min(factor, 64.0f) : 1.0f;
      break;
    }
    case D3D10_SB_OPCODE_EMIT: {
      bb_current->instructions.push_back(InstEmit{});
      break;
    }
    case D3D10_SB_OPCODE_EMITTHENCUT: {
      bb_current->instructions.push_back(InstEmit{});
      bb_current->instructions.push_back(InstCut{});
      break;
    }
    case D3D10_SB_OPCODE_CUT: {
      bb_current->instructions.push_back(InstCut{});
      break;
    }
    case D3D11_SB_OPCODE_EMIT_STREAM: {
      assert(Inst.m_Operands[0].m_Value[0] == 0 && "multiple streams not supported");
      bb_current->instructions.push_back(InstEmit{});
      break;
    }
    case D3D11_SB_OPCODE_EMITTHENCUT_STREAM: {
      assert(Inst.m_Operands[0].m_Value[0] == 0 && "multiple streams not supported");
      bb_current->instructions.push_back(InstEmit{});
      bb_current->instructions.push_back(InstCut{});
      break;
    }
    case D3D11_SB_OPCODE_CUT_STREAM: {
      assert(Inst.m_Operands[0].m_Value[0] == 0 && "multiple streams not supported");
      bb_current->instructions.push_back(InstCut{});
      break;
    }
    default:
      bb_current->instructions.push_back(readInstruction(Inst, shader_info, phase));
      break;
    }
  }

  // Without its declarations a hull shader has ~0 control points.
  if (sm50_shader->shader_type == D3D11_SB_HULL_SHADER &&
      (sm50_shader->input_control_point_count > kMaxControlPoints ||
       sm50_shader->output_control_point_count > kMaxControlPoints))
    return refuse("more than 32 control points, or their number not declared");

  if (bb_current != bb_return) {
    bb_current->target = BasicBlockUnconditionalBranch{bb_return};
    bb_current = bb_return;
  }

  std::unordered_map<uint32_t, bool> ends;
  for (auto bb : call_targets) {
    if (auto call = std::get_if<BasicBlockCall>(&bb->target); call && !calls_end(func_entries, call->func_id, 1, ends))
      return refuse("a call without a function, to itself, or over 32 deep");
  }

  size_t inlined_size = 0;
  while (!call_targets.empty()) {
    std::vector<BasicBlock *> new_call_targets;

    for (auto bb : call_targets) {
      auto call = std::get_if<BasicBlockCall>(&bb->target);
      if (!call)
        continue;
      auto func_entry = func_entries.find(call->func_id);
      std::unordered_map<BasicBlock *, BasicBlock *> visited;
      std::stack<BasicBlock *> block_to_redirect;

      auto clone = [&](BasicBlock *target) -> BasicBlock * {
        if (visited.contains(target))
          return visited.at(target);
        auto cloned = fresh_bb(target->debug_name.c_str());
        inlined_size += sizeof(BasicBlock) + target->instructions.size_bytes();
        cloned->instructions = target->instructions; // copy instructions
        visited.insert({target, cloned});
        block_to_redirect.push(target);
        return cloned;
      };

      auto call_return_point = call->return_point;
      bb->target = BasicBlockUnconditionalBranch{clone(func_entry->second)};

      while (!block_to_redirect.empty()) {
        if (inlined_size > kMaxInlinedSize)
          return refuse("over 16 MB of instructions from copied functions");
        auto current = block_to_redirect.top();
        block_to_redirect.pop();
        auto cloned = visited[current];
        cloned->target = std::visit(
            patterns{
                [](BasicBlockUndefined) -> BasicBlockTarget { return BasicBlockUndefined{}; },
                [=](BasicBlockReturn ret) -> BasicBlockTarget {
                  return BasicBlockUnconditionalBranch{call_return_point};
                },
                [&](BasicBlockUnconditionalBranch uncond) -> BasicBlockTarget {
                  return BasicBlockUnconditionalBranch{clone(uncond.target)};
                },
                [&](BasicBlockConditionalBranch cond) -> BasicBlockTarget {
                  return BasicBlockConditionalBranch{cond.cond, clone(cond.true_branch), clone(cond.false_branch)};
                },
                [&](BasicBlockSwitch swc) -> BasicBlockTarget {
                  BasicBlockSwitch new_swc;
                  new_swc.value = swc.value;
                  new_swc.case_default = clone(swc.case_default);
                  for (auto [val, case_] : swc.cases) {
                    new_swc.cases.insert({val, clone(case_)});
                  }
                  return new_swc;
                },
                [&](BasicBlockInstanceBarrier instance) -> BasicBlockTarget {
                  return BasicBlockInstanceBarrier{
                      instance.instance_count, clone(instance.active), clone(instance.sync)
                  };
                },
                [&](BasicBlockCall call) -> BasicBlockTarget {
                  return BasicBlockCall{call.func_id, clone(call.return_point)};
                },
            },
            current->target
        );
        std::visit(
            patterns{
                [&](BasicBlockCall &) { new_call_targets.push_back(cloned); },
                [](auto) {},
            },
            cloned->target
        );
      }
    }

    call_targets = new_call_targets;
  }

  return all_bb;
}

} // namespace dxmt::dxbc