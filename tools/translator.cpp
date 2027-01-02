#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <getopt.h>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "ast.hpp"
#include "block_layout.hpp"
#include "const_fold_dce.hpp"
#include "copy_coalesce.hpp"
#include "gvn.hpp"
#include "if_convert.hpp"
#include "inline.hpp"
#include "ir.hpp"
#include "irgen.hpp"
#include "ivsr.hpp"
#include "json_export.hpp"
#include "licm.hpp"
#include "loop_idiom.hpp"
#include "loop_rotate.hpp"
#include "mem2reg.hpp"
#include "mem_opt.hpp"
#include "parser.tab.hpp"
#include "pass.hpp"
#include "phi_elim.hpp"
#include "rv64/codegen.hpp"
#include "sccp.hpp"
#include "simplify_cfg.hpp"
#include "tre.hpp"
#include "x86_64/codegen.hpp"

static void printUsage(const char* prog) {
  std::cout << "Usage: " << prog << " [options] <input file>\n"
            << "Options:\n"
            << "  -o <file>                Write output to <file>\n"
            << "  -O0 | -O1 | -O2 | -O3    Optimization level (default: -O0)\n"
            << "  --target=x86_64|rv64   Target architecture (default: x86_64)\n"
            << "  --preprocess           Run `gcc -E -P` preprocessor before parsing\n"
            << "  --emit-ir              Emit textual SSA IR\n"
            << "  --emit-cfg             Emit Graphviz .dot control flow graph\n"
            << "  --emit-json            Emit full pipeline trace as JSON (passes, CFG, regalloc, asm)\n"
            << "  --print-after-all      Dump IR to stderr after each optimization pass\n"
            << "  --pass-stats           Print per-pass instruction count stats to stderr\n"
            << "  --dump-regalloc        Print live intervals & register allocation to stderr\n"
            << "  -h, --help             Show this help message\n";
}

static size_t countModuleInsts(const cc98::ir::Module& mod) {
  size_t n = 0;
  for (const auto& fn : mod.functions) {
    if (fn->isDecl) continue;
    for (const auto& bb : fn->blocks) n += bb->insts.size();
  }
  return n;
}

int main(int argc, char** argv) {
  std::string outPath;
  std::string target = "x86_64";
  std::vector<std::string> includeDirs;
  std::vector<std::string> defineMacros;
  int optLevel = 0;
  bool emitIR = false;
  bool emitCFG = false;
  bool emitJSON = false;
  bool preprocess = false;
  bool nostdinc = false;
  bool printAfterAll = false;
  bool passStats = false;
  bool dumpRegAlloc = false;

  static struct option longOpts[] = {
      {"emit-ir", no_argument, nullptr, 1001},
      {"emit-cfg", no_argument, nullptr, 1002},
      {"print-after-all", no_argument, nullptr, 1003},
      {"pass-stats", no_argument, nullptr, 1004},
      {"target", required_argument, nullptr, 1005},
      {"dump-regalloc", no_argument, nullptr, 1006},
      {"emit-json", no_argument, nullptr, 1007},
      {"preprocess", no_argument, nullptr, 1008},
      {"nostdinc", no_argument, nullptr, 1009},
      {"help", no_argument, nullptr, 'h'},
      {nullptr, 0, nullptr, 0},
  };

  int opt;
  while ((opt = getopt_long(argc, argv, "o:O:I:D:h", longOpts, nullptr)) != -1) {
    switch (opt) {
      case 'o':
        outPath = optarg;
        break;
      case 'O':
        optLevel = std::stoi(optarg);
        break;
      case 'I':
        includeDirs.push_back(optarg);
        break;
      case 'D':
        defineMacros.push_back(optarg);
        break;
      case 1001:
        emitIR = true;
        break;
      case 1002:
        emitCFG = true;
        break;
      case 1003:
        printAfterAll = true;
        break;
      case 1004:
        passStats = true;
        break;
      case 1005:
        target = optarg;
        break;
      case 1006:
        dumpRegAlloc = true;
        break;
      case 1007:
        emitJSON = true;
        break;
      case 1008:
        preprocess = true;
        break;
      case 1009:
        nostdinc = true;
        break;
      case 'h':
      default:
        printUsage(argv[0]);
        return opt == 'h' ? 0 : 1;
    }
  }

  if (optind >= argc) {
    std::cerr << "error: no input file\n";
    return 1;
  }
  if (target != "x86_64" && target != "rv64") {
    std::cerr << "error: unsupported target '" << target << "' (expected x86_64 or rv64)\n";
    return 1;
  }
  const char* inputFile = argv[optind];
  std::string preprocessedPath;
  if (preprocess) {
    preprocessedPath = "/tmp/cc98_pp_" + std::to_string(getpid()) + ".c";
    std::string cmd = "gcc -E -P -x c";
    if (nostdinc) cmd += " -nostdinc -U__GNUC__ -U__GNUC_MINOR__ -U__GNUC_PATCHLEVEL__ -D__cc98__=1";
    if (target == "rv64" && nostdinc)
      cmd += " -U__x86_64__ -U__amd64__ -D__riscv=1 -D__riscv_xlen=64 -D__riscv_float_abi_double=1";
    for (const auto& dir : includeDirs) {
      cmd += " -I \"" + dir + "\"";
    }
    for (const auto& def : defineMacros) {
      cmd += " -D\"" + def + "\"";
    }
    cmd += " \"" + std::string(inputFile) + "\" -o \"" + preprocessedPath + "\"";
    if (std::system(cmd.c_str()) != 0) {
      std::cerr << "Preprocessor (gcc -E) failed\n";
      return 1;
    }
    inputFile = preprocessedPath.c_str();
  }

  TranslationUnit* root = nullptr;
  int res = parse(inputFile, &root);
  if (!preprocessedPath.empty()) std::remove(preprocessedPath.c_str());
  if (res != 0) {
    std::cerr << "Parse error\n";
    return res;
  }

  cc98::ir::IRGen irgen(target == "rv64");
  std::unique_ptr<cc98::ir::Module> mod;
  try {
    mod = irgen.generate(root);
  } catch (const std::exception& e) {
    std::cerr << inputFile << ": error: " << e.what() << "\n";
    return 1;
  }

  if (!cc98::ir::verifyModule(*mod, std::cerr)) {
    std::cerr << "IR verification failed after IRGen\n";
    return 1;
  }

  std::vector<cc98::opt::PassRecord> allPasses;
  if (emitJSON) {
    size_t initialInsts = countModuleInsts(*mod);
    std::ostringstream oss;
    cc98::ir::printModule(*mod, oss);
    allPasses.push_back({"irgen", initialInsts, initialInsts, true, oss.str()});
  }

  if (optLevel >= 1) {
    cc98::opt::PassManager pm;
    pm.setPrintAfterAll(printAfterAll);
    pm.setVerifyAfterEach(true);
    pm.setCaptureSnapshots(emitJSON);

    pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
    pm.addPass(std::make_unique<cc98::opt::Mem2RegPass>());
    pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
    pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());

    if (optLevel >= 2) {
      pm.addPass(std::make_unique<cc98::opt::LICMPass>());
      pm.addPass(std::make_unique<cc98::opt::InlinePass>());
      pm.addPass(std::make_unique<cc98::opt::Mem2RegPass>());
      pm.addPass(std::make_unique<cc98::opt::SCCPPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
      pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
      pm.addPass(std::make_unique<cc98::opt::MemOptPass>());
      pm.addPass(std::make_unique<cc98::opt::GVNPass>());
      pm.addPass(std::make_unique<cc98::opt::LICMPass>());
      pm.addPass(std::make_unique<cc98::opt::LoopRotatePass>());
      pm.addPass(std::make_unique<cc98::opt::IfConvertPass>());
      pm.addPass(std::make_unique<cc98::opt::SCCPPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
      pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
      pm.addPass(std::make_unique<cc98::opt::LoopIdiomPass>());
      pm.addPass(std::make_unique<cc98::opt::IVSRPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
      pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
    }

    if (optLevel >= 3) {
      pm.addPass(std::make_unique<cc98::opt::TREPass>());
      pm.addPass(std::make_unique<cc98::opt::InlinePass>(64, /*allowSelfInline=*/true, /*maxSelfUnrolls=*/2));
      pm.addPass(std::make_unique<cc98::opt::SCCPPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
      pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
      pm.addPass(std::make_unique<cc98::opt::LoopRotatePass>());
      pm.addPass(std::make_unique<cc98::opt::IfConvertPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
      pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
    }

    if (!pm.run(*mod)) return 1;
    for (const auto& r : pm.records()) allPasses.push_back(r);

    if (passStats) {
      std::cerr << "=== Pass Statistics (-O" << optLevel << ") ===\n";
      for (const auto& rec : pm.records()) {
        std::cerr << "  " << rec.passName << ": " << rec.instsBefore << " -> " << rec.instsAfter
                  << " insts" << (rec.changed ? " (changed)" : "") << "\n";
      }
    }
  }

  std::ofstream fout;
  std::ostream* out = &std::cout;
  if (!outPath.empty()) {
    fout.open(outPath);
    if (!fout) {
      std::cerr << "Cannot open file " << outPath << " for writing\n";
      return 1;
    }
    out = &fout;
  }

  if (emitIR) {
    cc98::ir::printModule(*mod, *out);
  } else if (emitCFG) {
    cc98::ir::exportCFG(*mod, *out);
  } else if (emitJSON) {
    // Capture CFG of the optimized SSA IR before PhiElim
    std::ostringstream cfgBuf;
    // Clone-free: run PhiElim + codegen into string buffer, but we need SSA CFG first!
    // We serialize CFG directly from *mod by capturing asm after PhiElim in a separate pass,
    // OR simpler: serialize the SSA CFG before PhiElim, then run PhiElim & codegen!
    // Actually let's re-use exportCompilationJson by capturing SSA CFG snapshot via a second IRGen?
    // Even cleaner: run PhiElim on *mod AFTER serializing CFG, or build JSON in two clean halves!
    // Let's capture a quick copy of SSA CFG by printing CFG before PhiElim -> wait:
    // exportCompilationJson takes ssaModule, so let's run codegen on a fresh IRGen? No, even faster:
    // Just run PhiElim, note PhiElim only adds crit blocks & replaces Phi with Copy;
    // actually we want the exact SSA CFG (with Phi nodes!) in the JSON!
    // So let's write a helper that serializes the CFG from *mod before PhiElim!
    std::ostringstream asmBuf;
    // Snapshot SSA CFG JSON before PhiElim mutates *mod
    std::ostringstream ssaCfgJson;
    ssaCfgJson << "[\n";
    bool firstFn = true;
    for (const auto& fn : mod->functions) {
      if (fn->isDecl) continue;
      if (!firstFn) ssaCfgJson << ",\n";
      firstFn = false;
      ssaCfgJson << "    {\"name\": \"" << cc98::ir::escapeJson(fn->name) << "\", \"blocks\": [\n";
      for (size_t bi = 0; bi < fn->blocks.size(); ++bi) {
        const auto& bb = fn->blocks[bi];
        ssaCfgJson << "      {\"name\": \"" << cc98::ir::escapeJson(bb->name) << "\", \"insts\": [";
        for (size_t ii = 0; ii < bb->insts.size(); ++ii) {
          if (ii > 0) ssaCfgJson << ", ";
          ssaCfgJson << "\"" << cc98::ir::escapeJson(cc98::ir::formatInst(*bb->insts[ii])) << "\"";
        }
        ssaCfgJson << "], \"edges\": [";
        if (!bb->insts.empty()) {
          const cc98::ir::Inst* term = bb->insts.back().get();
          if (term->op == cc98::ir::Opcode::Br && term->targetTrue) {
            ssaCfgJson << "{\"target\": \"" << cc98::ir::escapeJson(term->targetTrue->name)
                       << "\", \"label\": \"\"}";
          } else if (term->op == cc98::ir::Opcode::CondBr) {
            bool emitted = false;
            if (term->targetTrue) {
              ssaCfgJson << "{\"target\": \"" << cc98::ir::escapeJson(term->targetTrue->name)
                         << "\", \"label\": \"T\"}";
              emitted = true;
            }
            if (term->targetFalse) {
              if (emitted) ssaCfgJson << ", ";
              ssaCfgJson << "{\"target\": \"" << cc98::ir::escapeJson(term->targetFalse->name)
                         << "\", \"label\": \"F\"}";
            }
          }
        }
        ssaCfgJson << "]}" << (bi + 1 < fn->blocks.size() ? "," : "") << "\n";
      }
      ssaCfgJson << "    ]}";
    }
    ssaCfgJson << "\n  ]";

    cc98::opt::PhiElimPass phiElim;
    cc98::opt::CopyCoalescePass copyCoalesce;
    cc98::opt::BlockLayoutPass blockLayout;
    for (auto& fn : mod->functions) {
      if (!fn->isDecl) {
        phiElim.run(*fn);
        if (optLevel >= 1) copyCoalesce.run(*fn);
        if (optLevel >= 2) blockLayout.run(*fn);
        fn->rebuildCFG();
      }
    }

    struct JsonRegAlloc {
      std::string name;
      cc98::backend::RegAllocResult ra;
      const char* const* regNames;
      int numRegs;
    };
    std::vector<JsonRegAlloc> regallocs;
    if (target == "x86_64") {
      cc98::backend::x86_64::X86CodeGen codegen;
      codegen.emitModule(*mod, asmBuf);
      for (const auto& entry : codegen.allRegAlloc()) {
        regallocs.push_back({entry.name, entry.ra, entry.regNames, entry.numRegs});
      }
    } else {
      cc98::backend::rv64::RV64CodeGen codegen;
      codegen.emitModule(*mod, asmBuf);
      for (const auto& [fname, ra] : codegen.allRegAlloc()) {
        regallocs.push_back({fname, ra, cc98::backend::rv64::RV64CodeGen::kAllocRegs,
                             cc98::backend::rv64::RV64CodeGen::kNumAllocRegs});
      }
    }

    *out << "{\n"
         << "  \"target\": \"" << cc98::ir::escapeJson(target) << "\",\n"
         << "  \"optLevel\": " << optLevel << ",\n"
         << "  \"passes\": [\n";
    for (size_t i = 0; i < allPasses.size(); ++i) {
      const auto& p = allPasses[i];
      *out << "    {\"name\": \"" << cc98::ir::escapeJson(p.passName)
           << "\", \"instsBefore\": " << p.instsBefore << ", \"instsAfter\": " << p.instsAfter
           << ", \"changed\": " << (p.changed ? "true" : "false") << ", \"ir\": \""
           << cc98::ir::escapeJson(p.irSnapshot) << "\"}" << (i + 1 < allPasses.size() ? "," : "")
           << "\n";
    }
    *out << "  ],\n"
         << "  \"cfg\": " << ssaCfgJson.str() << ",\n"
         << "  \"regalloc\": [\n";
    for (size_t fi = 0; fi < regallocs.size(); ++fi) {
      const auto& entry = regallocs[fi];
      *out << "    {\"name\": \"" << cc98::ir::escapeJson(entry.name)
           << "\", \"numRegs\": " << entry.numRegs << ", \"inRegs\": " << entry.ra.regOf.size()
           << ", \"spilled\": " << entry.ra.spilled.size() << ", \"intervals\": [\n";
      for (size_t ii = 0; ii < entry.ra.intervals.size(); ++ii) {
        const auto& iv = entry.ra.intervals[ii];
        auto rit = entry.ra.regOf.find(iv.vreg);
        std::string regStr = (rit != entry.ra.regOf.end()) ? entry.regNames[rit->second] : "SPILL";
        *out << "      {\"vreg\": " << iv.vreg << ", \"start\": " << iv.start
             << ", \"end\": " << iv.end << ", \"segments\": " << iv.segments
             << ", \"crossesCall\": " << (iv.crossesCall ? "true" : "false") << ", \"reg\": \""
             << cc98::ir::escapeJson(regStr) << "\"}"
             << (ii + 1 < entry.ra.intervals.size() ? "," : "") << "\n";
      }
      *out << "    ]}" << (fi + 1 < regallocs.size() ? "," : "") << "\n";
    }
    *out << "  ],\n"
         << "  \"asm\": \"" << cc98::ir::escapeJson(asmBuf.str()) << "\"\n"
         << "}\n";
  } else {
    cc98::opt::PhiElimPass phiElim;
    cc98::opt::CopyCoalescePass copyCoalesce;
    cc98::opt::BlockLayoutPass blockLayout;
    for (auto& fn : mod->functions) {
      if (!fn->isDecl) {
        phiElim.run(*fn);
        if (optLevel >= 1) copyCoalesce.run(*fn);
        if (optLevel >= 2) blockLayout.run(*fn);
        fn->rebuildCFG();
      }
    }
    if (target == "x86_64") {
      cc98::backend::x86_64::X86CodeGen codegen;
      codegen.setDumpRegAlloc(dumpRegAlloc);
      codegen.emitModule(*mod, *out);
    } else {
      cc98::backend::rv64::RV64CodeGen codegen;
      codegen.setDumpRegAlloc(dumpRegAlloc);
      codegen.emitModule(*mod, *out);
    }
  }

  return 0;
}
