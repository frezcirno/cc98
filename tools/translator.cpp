#include <fstream>
#include <getopt.h>
#include <iostream>
#include <memory>
#include <string>

#include "ast.hpp"
#include "const_fold_dce.hpp"
#include "gvn.hpp"
#include "ir.hpp"
#include "irgen.hpp"
#include "mem2reg.hpp"
#include "parser.tab.hpp"
#include "pass.hpp"
#include "phi_elim.hpp"
#include "rv64/codegen.hpp"
#include "simplify_cfg.hpp"
#include "x86_64/codegen.hpp"

static void printUsage(const char* prog) {
  std::cout << "Usage: " << prog << " [options] <input file>\n"
            << "Options:\n"
            << "  -o <file>              Write output to <file>\n"
            << "  -O0 | -O1 | -O2        Optimization level (default: -O0)\n"
            << "  --target=x86_64|rv64   Target architecture (default: x86_64)\n"
            << "  --emit-ir              Emit textual SSA IR\n"
            << "  --emit-cfg             Emit Graphviz .dot control flow graph\n"
            << "  --print-after-all      Dump IR to stderr after each optimization pass\n"
            << "  --pass-stats           Print per-pass instruction count stats to stderr\n"
            << "  --dump-regalloc        Print live intervals & register allocation to stderr\n"
            << "  -h, --help             Show this help message\n";
}

int main(int argc, char** argv) {
  std::string outPath;
  std::string target = "x86_64";
  int optLevel = 0;
  bool emitIR = false;
  bool emitCFG = false;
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
      {"help", no_argument, nullptr, 'h'},
      {nullptr, 0, nullptr, 0},
  };

  int opt;
  while ((opt = getopt_long(argc, argv, "o:O:h", longOpts, nullptr)) != -1) {
    switch (opt) {
      case 'o':
        outPath = optarg;
        break;
      case 'O':
        optLevel = std::stoi(optarg);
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

  TranslationUnit* root = nullptr;
  int res = parse(inputFile, &root);
  if (res != 0) {
    std::cerr << "Parse error\n";
    return res;
  }

  cc98::ir::IRGen irgen;
  std::unique_ptr<cc98::ir::Module> mod = irgen.generate(root);

  if (!cc98::ir::verifyModule(*mod, std::cerr)) {
    std::cerr << "IR verification failed after IRGen\n";
    return 1;
  }

  if (optLevel >= 1) {
    cc98::opt::PassManager pm;
    pm.setPrintAfterAll(printAfterAll);
    pm.setVerifyAfterEach(true);

    pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
    pm.addPass(std::make_unique<cc98::opt::Mem2RegPass>());
    pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
    pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());

    if (optLevel >= 2) {
      pm.addPass(std::make_unique<cc98::opt::GVNPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
      pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
    }

    pm.run(*mod);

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
  } else {
    // Deconstruct SSA Phi nodes before target codegen
    cc98::opt::PhiElimPass phiElim;
    for (auto& fn : mod->functions) {
      if (!fn->isDecl) {
        phiElim.run(*fn);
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
