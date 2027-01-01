#pragma once

#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "ir.hpp"
#include "pass.hpp"
#include "regalloc.hpp"

namespace cc98::ir {

inline std::string escapeJson(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 16);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

inline void exportCompilationJson(
    const std::string& target, int optLevel, const std::vector<opt::PassRecord>& passes,
    const Module& ssaModule,
    const std::vector<std::pair<std::string, backend::RegAllocResult>>& regallocs,
    const char* const* regNames, int numRegs, const std::string& asmCode, std::ostream& os) {
  os << "{\n";
  os << "  \"target\": \"" << escapeJson(target) << "\",\n";
  os << "  \"optLevel\": " << optLevel << ",\n";

  // 1. Passes timeline
  os << "  \"passes\": [\n";
  for (size_t i = 0; i < passes.size(); ++i) {
    const auto& p = passes[i];
    os << "    {\"name\": \"" << escapeJson(p.passName) << "\", \"instsBefore\": " << p.instsBefore
       << ", \"instsAfter\": " << p.instsAfter << ", \"changed\": " << (p.changed ? "true" : "false")
       << ", \"ir\": \"" << escapeJson(p.irSnapshot) << "\"}" << (i + 1 < passes.size() ? "," : "")
       << "\n";
  }
  os << "  ],\n";

  // 2. CFG of optimized SSA module
  os << "  \"cfg\": [\n";
  bool firstFn = true;
  for (const auto& fn : ssaModule.functions) {
    if (fn->isDecl) continue;
    if (!firstFn) os << ",\n";
    firstFn = false;
    os << "    {\"name\": \"" << escapeJson(fn->name) << "\", \"blocks\": [\n";
    for (size_t bi = 0; bi < fn->blocks.size(); ++bi) {
      const auto& bb = fn->blocks[bi];
      os << "      {\"name\": \"" << escapeJson(bb->name) << "\", \"insts\": [";
      for (size_t ii = 0; ii < bb->insts.size(); ++ii) {
        if (ii > 0) os << ", ";
        os << "\"" << escapeJson(formatInst(*bb->insts[ii])) << "\"";
      }
      os << "], \"edges\": [";
      if (!bb->insts.empty()) {
        const Inst* term = bb->insts.back().get();
        if (term->op == Opcode::Br && term->targetTrue) {
          os << "{\"target\": \"" << escapeJson(term->targetTrue->name) << "\", \"label\": \"\"}";
        } else if (term->op == Opcode::CondBr) {
          bool emitted = false;
          if (term->targetTrue) {
            os << "{\"target\": \"" << escapeJson(term->targetTrue->name) << "\", \"label\": \"T\"}";
            emitted = true;
          }
          if (term->targetFalse) {
            if (emitted) os << ", ";
            os << "{\"target\": \"" << escapeJson(term->targetFalse->name) << "\", \"label\": \"F\"}";
          }
        }
      }
      os << "]}" << (bi + 1 < fn->blocks.size() ? "," : "") << "\n";
    }
    os << "    ]}";
  }
  os << "\n  ],\n";

  // 3. Register Allocation & Live Intervals
  os << "  \"regalloc\": [\n";
  for (size_t fi = 0; fi < regallocs.size(); ++fi) {
    const auto& [fname, ra] = regallocs[fi];
    os << "    {\"name\": \"" << escapeJson(fname) << "\", \"numRegs\": " << numRegs
       << ", \"inRegs\": " << ra.regOf.size() << ", \"spilled\": " << ra.spilled.size()
       << ", \"intervals\": [\n";
    for (size_t ii = 0; ii < ra.intervals.size(); ++ii) {
      const auto& iv = ra.intervals[ii];
      auto rit = ra.regOf.find(iv.vreg);
      std::string regStr = (rit != ra.regOf.end()) ? regNames[rit->second] : "SPILL";
      os << "      {\"vreg\": " << iv.vreg << ", \"start\": " << iv.start << ", \"end\": " << iv.end
         << ", \"crossesCall\": " << (iv.crossesCall ? "true" : "false") << ", \"reg\": \""
         << escapeJson(regStr) << "\"}" << (ii + 1 < ra.intervals.size() ? "," : "") << "\n";
    }
    os << "    ]}" << (fi + 1 < regallocs.size() ? "," : "") << "\n";
  }
  os << "  ],\n";

  // 4. Target Assembly
  os << "  \"asm\": \"" << escapeJson(asmCode) << "\"\n";
  os << "}\n";
}

}  // namespace cc98::ir
