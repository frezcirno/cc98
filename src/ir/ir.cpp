#include "ir.hpp"

#include <algorithm>
#include <sstream>
#include <unordered_set>

namespace cc98::ir {

void Function::rebuildCFG() {
  for (auto& bb : blocks) {
    bb->preds.clear();
    bb->succs.clear();
  }
  auto addEdge = [](BasicBlock* from, BasicBlock* to) {
    if (!to) return;
    if (std::find(from->succs.begin(), from->succs.end(), to) == from->succs.end())
      from->succs.push_back(to);
    if (std::find(to->preds.begin(), to->preds.end(), from) == to->preds.end())
      to->preds.push_back(from);
  };
  for (auto& bb : blocks) {
    if (bb->insts.empty()) continue;
    const Inst* term = bb->insts.back().get();
    if (term->op == Opcode::Br) {
      addEdge(bb.get(), term->targetTrue);
    } else if (term->op == Opcode::CondBr) {
      addEdge(bb.get(), term->targetTrue);
      addEdge(bb.get(), term->targetFalse);
    } else if (term->op == Opcode::Switch) {
      addEdge(bb.get(), term->switchDefault);
      for (const auto& [cval, target] : term->switchCases) {
        addEdge(bb.get(), target);
      }
    }
  }
}

const char* opcodeName(Opcode op) {
  switch (op) {
    case Opcode::Alloca: return "alloca";
    case Opcode::DynAlloca: return "dynalloca";
    case Opcode::Load: return "load";
    case Opcode::Store: return "store";
    case Opcode::Gep: return "gep";
    case Opcode::Add: return "add";
    case Opcode::Sub: return "sub";
    case Opcode::Mul: return "mul";
    case Opcode::SDiv: return "sdiv";
    case Opcode::SRem: return "srem";
    case Opcode::And: return "and";
    case Opcode::Or: return "or";
    case Opcode::Xor: return "xor";
    case Opcode::Shl: return "shl";
    case Opcode::AShr: return "ashr";
    case Opcode::LShr: return "lshr";
    case Opcode::Neg: return "neg";
    case Opcode::Not: return "not";
    case Opcode::LNot: return "lnot";
    case Opcode::ICmp: return "icmp";
    case Opcode::Select: return "select";
    case Opcode::Br: return "br";
    case Opcode::CondBr: return "condbr";
    case Opcode::Switch: return "switch";
    case Opcode::Ret: return "ret";
    case Opcode::Call: return "call";
    case Opcode::Phi: return "phi";
    case Opcode::Copy: return "copy";
    case Opcode::UDiv: return "udiv";
    case Opcode::URem: return "urem";
    case Opcode::FAdd: return "fadd";
    case Opcode::FSub: return "fsub";
    case Opcode::FMul: return "fmul";
    case Opcode::FDiv: return "fdiv";
    case Opcode::FNeg: return "fneg";
    case Opcode::FCmp: return "fcmp";
    case Opcode::SIToFP: return "sitofp";
    case Opcode::FPToSI: return "fptosi";
    case Opcode::UIToFP: return "uitofp";
    case Opcode::FPToUI: return "fptoui";
    case Opcode::F32Pack: return "f32.pack";
    case Opcode::F32Unpack: return "f32.unpack";
    case Opcode::F32Round: return "f32.round";
    case Opcode::VaStart: return "va_start";
    case Opcode::CallRet2: return "callret2";
  }
  return "unknown";
}

const char* icmpPredName(ICmpPred pred) {
  switch (pred) {
    case ICmpPred::LT: return "lt";
    case ICmpPred::LE: return "le";
    case ICmpPred::GT: return "gt";
    case ICmpPred::GE: return "ge";
    case ICmpPred::EQ: return "eq";
    case ICmpPred::NE: return "ne";
    case ICmpPred::ULT: return "ult";
    case ICmpPred::ULE: return "ule";
    case ICmpPred::UGT: return "ugt";
    case ICmpPred::UGE: return "uge";
  }
  return "?";
}

const char* typeName(IRType ty) {
  switch (ty) {
    case IRType::Void: return "void";
    case IRType::I64: return "i64";
    case IRType::Ptr: return "ptr";
  }
  return "?";
}

std::string formatOperand(const Operand& op) {
  switch (op.kind) {
    case Operand::Kind::None: return "<none>";
    case Operand::Kind::Imm: return std::to_string(op.imm);
    case Operand::Kind::VReg: return "%" + std::to_string(op.vreg);
    case Operand::Kind::Global: return "@" + op.globalName;
  }
  return "?";
}

std::string formatInst(const Inst& inst) {
  std::ostringstream os;
  if (inst.result >= 0) {
    os << "%" << inst.result << " = ";
  }
  switch (inst.op) {
    case Opcode::Alloca:
      os << "alloca i64, " << inst.allocSlots;
      break;
    case Opcode::DynAlloca:
      os << "dynalloca " << formatOperand(inst.args[0]);
      break;
    case Opcode::Load:
      os << "load";
      if (inst.memVolatile) os << " volatile";
      if (inst.memWidth != 8) os << ".i" << (inst.memWidth * 8);
      os << " " << formatOperand(inst.args[0]);
      break;
    case Opcode::Store:
      os << "store";
      if (inst.memVolatile) os << " volatile";
      if (inst.memWidth != 8) os << ".i" << (inst.memWidth * 8);
      os << " " << formatOperand(inst.args[0]) << ", " << formatOperand(inst.args[1]);
      break;
    case Opcode::Gep:
      os << "gep " << formatOperand(inst.args[0]) << ", " << formatOperand(inst.args[1])
         << ", stride=" << inst.gepStride;
      break;
    case Opcode::ICmp:
      os << "icmp " << icmpPredName(inst.pred) << " " << formatOperand(inst.args[0]) << ", "
         << formatOperand(inst.args[1]);
      break;
    case Opcode::Br:
      os << "br %" << (inst.targetTrue ? inst.targetTrue->name : "<null>");
      break;
    case Opcode::CondBr:
      os << "condbr " << formatOperand(inst.args[0]) << ", %"
         << (inst.targetTrue ? inst.targetTrue->name : "<null>") << ", %"
         << (inst.targetFalse ? inst.targetFalse->name : "<null>");
      break;
    case Opcode::Switch:
      os << "switch " << formatOperand(inst.args[0]) << ", default %"
         << (inst.switchDefault ? inst.switchDefault->name : "<null>") << " [";
      for (size_t i = 0; i < inst.switchCases.size(); ++i) {
        if (i > 0) os << ", ";
        os << inst.switchCases[i].first << ": %" << inst.switchCases[i].second->name;
      }
      os << "]";
      break;
    case Opcode::Ret:
      if (inst.args.empty())
        os << "ret void";
      else
        os << "ret " << formatOperand(inst.args[0]);
      break;
    case Opcode::FCmp:
      os << "fcmp " << icmpPredName(inst.pred) << " " << formatOperand(inst.args[0]) << ", "
         << formatOperand(inst.args[1]);
      break;
    case Opcode::Call:
      if (inst.indirect)
        os << "call *(";
      else
        os << "call @" << inst.callee << "(";
      for (size_t i = 0; i < inst.args.size(); ++i) {
        if (i > 0) os << ", ";
        os << formatOperand(inst.args[i]);
      }
      os << ")";
      break;
    case Opcode::Phi:
      os << "phi ";
      for (size_t i = 0; i < inst.phiIncoming.size(); ++i) {
        if (i > 0) os << ", ";
        os << "[" << formatOperand(inst.phiIncoming[i].first) << ", %"
           << inst.phiIncoming[i].second->name << "]";
      }
      break;
    default:
      os << opcodeName(inst.op) << (inst.fp32 ? ".f32 " : " ");
      for (size_t i = 0; i < inst.args.size(); ++i) {
        if (i > 0) os << ", ";
        os << formatOperand(inst.args[i]);
      }
      break;
  }
  return os.str();
}

void printModule(const Module& mod, std::ostream& os) {
  for (const auto& s : mod.strings) {
    os << "@" << s.label << " = const str " << s.raw << "\n";
  }
  for (const auto& g : mod.globals) {
    os << "@" << g.name << " = " << (g.isStatic ? "internal " : "") << "global [" << g.size
       << " x i8], align " << g.align;
    if (g.hasInit) {
      os << " = {";
      for (size_t i = 0; i < g.data.size(); ++i) {
        const auto& d = g.data[i];
        if (i > 0) os << ", ";
        if (d.kind == DataItem::Kind::Int) os << "i" << d.size * 8 << " " << d.val;
        else if (d.kind == DataItem::Kind::Sym) os << "ptr @" << d.sym << (d.val ? "+" + std::to_string(d.val) : "");
        else os << "zero " << d.size;
      }
      os << "}";
    }
    os << "\n";
  }
  if (!mod.globals.empty() || !mod.strings.empty()) os << "\n";

  for (const auto& fn : mod.functions) {
    os << (fn->isDecl ? "declare " : "define ") << typeName(fn->retType) << " @" << fn->name << "(";
    for (size_t i = 0; i < fn->params.size(); ++i) {
      if (i > 0) os << ", ";
      os << typeName(fn->params[i].type) << " %" << fn->params[i].vreg;
    }
    os << ")";
    if (fn->isDecl) {
      os << "\n";
      continue;
    }
    os << " {\n";
    for (const auto& bb : fn->blocks) {
      os << bb->name << ":";
      if (!bb->preds.empty()) {
        os << "   ; preds = ";
        for (size_t i = 0; i < bb->preds.size(); ++i) {
          if (i > 0) os << ", ";
          os << "%" << bb->preds[i]->name;
        }
      }
      os << "\n";
      for (const auto& inst : bb->insts) {
        os << "  " << formatInst(*inst) << "\n";
      }
    }
    os << "}\n\n";
  }
}

static std::string escapeDot(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '"' || c == '\\' || c == '<' || c == '>' || c == '{' || c == '}' || c == '|')
      out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

void exportCFG(const Module& mod, std::ostream& os) {
  os << "digraph cc98_cfg {\n";
  os << "  node [shape=record, fontname=\"monospace\", fontsize=10];\n";
  for (const auto& fn : mod.functions) {
    if (fn->isDecl) continue;
    os << "  subgraph cluster_" << fn->name << " {\n";
    os << "    label=\"@" << fn->name << "\";\n";
    for (const auto& bb : fn->blocks) {
      std::string nodeId = fn->name + "_" + bb->name;
      std::replace(nodeId.begin(), nodeId.end(), '.', '_');
      os << "    " << nodeId << " [label=\"{" << escapeDot(bb->name) << ":";
      for (const auto& inst : bb->insts) {
        os << "\\l  " << escapeDot(formatInst(*inst));
      }
      os << "\\l}\"];\n";
    }
    for (const auto& bb : fn->blocks) {
      if (bb->insts.empty()) continue;
      std::string fromId = fn->name + "_" + bb->name;
      std::replace(fromId.begin(), fromId.end(), '.', '_');
      const Inst* term = bb->insts.back().get();
      if (term->op == Opcode::Br && term->targetTrue) {
        std::string toId = fn->name + "_" + term->targetTrue->name;
        std::replace(toId.begin(), toId.end(), '.', '_');
        os << "    " << fromId << " -> " << toId << ";\n";
      } else if (term->op == Opcode::CondBr) {
        if (term->targetTrue) {
          std::string toId = fn->name + "_" + term->targetTrue->name;
          std::replace(toId.begin(), toId.end(), '.', '_');
          os << "    " << fromId << " -> " << toId << " [label=\"T\", color=\"darkgreen\"];\n";
        }
        if (term->targetFalse) {
          std::string toId = fn->name + "_" + term->targetFalse->name;
          std::replace(toId.begin(), toId.end(), '.', '_');
          os << "    " << fromId << " -> " << toId << " [label=\"F\", color=\"firebrick\"];\n";
        }
      }
    }
    os << "  }\n";
  }
  os << "}\n";
}

bool verifyModule(const Module& mod, std::ostream& err) {
  bool ok = true;
  for (const auto& fn : mod.functions) {
    if (fn->isDecl) continue;
    if (fn->blocks.empty()) {
      err << "[verify] function @" << fn->name << " has no basic blocks\n";
      ok = false;
      continue;
    }

    std::unordered_set<const BasicBlock*> blockSet;
    std::unordered_set<int> definedVRegs;
    for (const auto& p : fn->params) definedVRegs.insert(p.vreg);
    for (const auto& bb : fn->blocks) {
      blockSet.insert(bb.get());
      for (const auto& inst : bb->insts) {
        if (inst->result >= 0) {
          if (!definedVRegs.insert(inst->result).second) {
            err << "[verify] @" << fn->name << ": duplicate definition of %" << inst->result
                << "\n";
            ok = false;
          }
        }
      }
    }

    for (const auto& bb : fn->blocks) {
      if (bb->insts.empty()) {
        err << "[verify] @" << fn->name << " %" << bb->name << ": empty basic block\n";
        ok = false;
        continue;
      }
      bool seenNonPhi = false;
      for (size_t i = 0; i < bb->insts.size(); ++i) {
        const Inst* inst = bb->insts[i].get();
        if (inst->op == Opcode::Phi) {
          if (seenNonPhi) {
            err << "[verify] @" << fn->name << " %" << bb->name
                << ": phi instruction after non-phi instruction\n";
            ok = false;
          }
        } else {
          seenNonPhi = true;
        }
        if (inst->isTerminator() && i + 1 != bb->insts.size()) {
          err << "[verify] @" << fn->name << " %" << bb->name
              << ": terminator in middle of basic block\n";
          ok = false;
        }
        if (i + 1 == bb->insts.size() && !inst->isTerminator()) {
          err << "[verify] @" << fn->name << " %" << bb->name
              << ": basic block does not end with a terminator\n";
          ok = false;
        }
        if (inst->op == Opcode::Switch) {
          if (!blockSet.count(inst->switchDefault) ||
              std::any_of(inst->switchCases.begin(), inst->switchCases.end(),
                          [&](const auto& c) { return !blockSet.count(c.second); })) {
            err << "[verify] @" << fn->name << ": invalid switch target\n";
            ok = false;
          }
        }
        if (inst->op == Opcode::Phi) {
          std::unordered_set<const BasicBlock*> missing(bb->preds.begin(), bb->preds.end());
          for (const auto& [val, pred] : inst->phiIncoming) {
            if (!missing.erase(pred) || val.isNone() ||
                (val.isVReg() && !definedVRegs.count(val.vreg))) {
              err << "[verify] @" << fn->name << " %" << bb->name << ": invalid phi incoming\n";
              ok = false;
            }
          }
          if (!missing.empty()) {
            err << "[verify] @" << fn->name << " %" << bb->name << ": missing phi incoming\n";
            ok = false;
          }
        }
        if (inst->op == Opcode::Br && !blockSet.count(inst->targetTrue)) {
          err << "[verify] @" << fn->name << " %" << bb->name << ": invalid br target\n";
          ok = false;
        }
        if (inst->op == Opcode::CondBr &&
            (!blockSet.count(inst->targetTrue) || !blockSet.count(inst->targetFalse))) {
          err << "[verify] @" << fn->name << " %" << bb->name << ": invalid condbr target\n";
          ok = false;
        }
        for (const auto& arg : inst->args) {
          if (arg.isVReg() && !definedVRegs.count(arg.vreg)) {
            err << "[verify] @" << fn->name << " %" << bb->name << ": undefined vreg %" << arg.vreg
                << "\n";
            ok = false;
          }
        }
      }
    }
  }
  return ok;
}

}  // namespace cc98::ir
