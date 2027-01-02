#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
#include "cpp.hpp"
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
#include "loop_unroll.hpp"
#include "mem2reg.hpp"
#include "mem_opt.hpp"
#include "parser.tab.hpp"
#include "pass.hpp"
#include "phi_elim.hpp"
#include "rv64/codegen.hpp"
#include "sccp.hpp"
#include "simplify_cfg.hpp"
#include "sroa.hpp"
#include "tre.hpp"
#include "x86_64/codegen.hpp"

namespace fs = std::filesystem;

static void printUsage(const char* prog) {
  std::cout << "Usage: " << prog << " [options] <input files...>\n"
            << "Options:\n"
            << "  -E                       Preprocess only (built-in C99 preprocessor)\n"
            << "  -S                       Compile only; emit assembly (.s)\n"
            << "  -c                       Compile and assemble to object file (.o)\n"
            << "  -o <file>                Write output to <file>\n"
            << "  -O0 | -O1 | -O2 | -O3    Optimization level (default: -O0)\n"
            << "  -I <dir>                 Add directory to include search path\n"
            << "  -D <name>[=<val>]        Define preprocessor macro\n"
            << "  -U <name>                Undefine preprocessor macro\n"
            << "  -l<lib>, -L<dir>, -Wl,*  Linker flags (forwarded in link mode)\n"
            << "  --target=x86_64|rv64     Target architecture (default: x86_64)\n"
            << "  --preprocess             Run built-in C99 preprocessor before parsing\n"
            << "  --gcc-cpp                Use external `gcc -E` instead of built-in preprocessor\n"
            << "  --nostdinc, -nostdinc    Do not search built-in standard include directory\n"
            << "  --emit-ir                Emit textual SSA IR\n"
            << "  --emit-cfg               Emit Graphviz .dot control flow graph\n"
            << "  --emit-json              Emit full pipeline trace as JSON (passes, CFG, regalloc, asm)\n"
            << "  --print-after-all        Dump IR to stderr after each optimization pass\n"
            << "  --pass-stats             Print per-pass instruction count stats to stderr\n"
            << "  --dump-regalloc          Print live intervals & register allocation to stderr\n"
            << "  -h, --help               Show this help message\n";
}

static std::string shellQuote(const std::string& s) {
  std::string r = "'";
  for (char c : s) {
    if (c == '\'') r += "'\\''";
    else r.push_back(c);
  }
  r.push_back('\'');
  return r;
}

static std::string detectBuiltinIncludeDir(const char* argv0) {
  char buf[4096];
  ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  fs::path exePath;
  if (len > 0) {
    buf[len] = '\0';
    exePath = fs::path(buf);
  } else {
    std::error_code ec;
    exePath = fs::weakly_canonical(fs::path(argv0), ec);
  }
  fs::path inc = exePath.parent_path() / "include";
  std::error_code ec;
  if (fs::is_directory(inc, ec)) return inc.string();
  return "include";
}

static size_t countModuleInsts(const cc98::ir::Module& mod) {
  size_t n = 0;
  for (const auto& fn : mod.functions) {
    if (fn->isDecl) continue;
    for (const auto& bb : fn->blocks) n += bb->insts.size();
  }
  return n;
}

struct CompileConfig {
  std::string target = "x86_64";
  std::string builtinIncDir;
  std::vector<std::string> includeDirs;
  std::vector<std::string> defineMacros;
  std::vector<std::string> undefMacros;
  int optLevel = 0;
  bool emitIR = false;
  bool emitCFG = false;
  bool emitJSON = false;
  bool preprocess = false;
  bool useGccCpp = false;
  bool nostdinc = false;
  bool printAfterAll = false;
  bool passStats = false;
  bool dumpRegAlloc = false;
};

static int preprocessToString(const std::string& inputFile, const CompileConfig& cfg, std::string& outText) {
  if (cfg.useGccCpp) {
    std::string tmpPath = "/tmp/cc98_gpp_" + std::to_string(getpid()) + ".c";
    std::string cmd = "gcc -E -P -x c";
    if (cfg.nostdinc) cmd += " -nostdinc -U__GNUC__ -U__GNUC_MINOR__ -U__GNUC_PATCHLEVEL__ -D__cc98__=1";
    if (cfg.target == "rv64" && cfg.nostdinc) {
      cmd += " -U__x86_64__ -U__amd64__ -D__riscv=1 -D__riscv_xlen=64 -D__riscv_float_abi_double=1";
    }
    for (const auto& dir : cfg.includeDirs) cmd += " -I " + shellQuote(dir);
    for (const auto& def : cfg.defineMacros) cmd += " -D" + shellQuote(def);
    for (const auto& und : cfg.undefMacros) cmd += " -U" + shellQuote(und);
    cmd += " " + shellQuote(inputFile) + " -o " + shellQuote(tmpPath);
    if (std::system(cmd.c_str()) != 0) {
      std::cerr << "Preprocessor (gcc -E) failed\n";
      std::remove(tmpPath.c_str());
      return 1;
    }
    std::ifstream ifs(tmpPath, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    outText = oss.str();
    std::remove(tmpPath.c_str());
    return 0;
  }

  cc98::frontend::PreprocessorOptions ppOpts;
  ppOpts.includeDirs = cfg.includeDirs;
  ppOpts.systemIncludeDirs = {cfg.builtinIncDir};
  ppOpts.defines = cfg.defineMacros;
  ppOpts.undefs = cfg.undefMacros;
  ppOpts.target = cfg.target;
  ppOpts.nostdinc = cfg.nostdinc;

  try {
    cc98::frontend::Preprocessor pp(std::move(ppOpts));
    outText = pp.processFile(inputFile);
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
  }
}

static int compileCFileToStream(const std::string& inputFile, const CompileConfig& cfg, int unitIdx,
                                std::ostream& out) {
  std::string parsePath = inputFile;
  std::string tmpPath;

  if (cfg.preprocess) {
    std::string ppText;
    if (preprocessToString(inputFile, cfg, ppText) != 0) return 1;
    tmpPath = "/tmp/cc98_pp_" + std::to_string(getpid()) + "_" + std::to_string(unitIdx) + ".c";
    {
      std::ofstream ofs(tmpPath, std::ios::binary);
      if (!ofs) {
        std::cerr << "error: cannot write temporary file " << tmpPath << "\n";
        return 1;
      }
      ofs << ppText;
    }
    parsePath = tmpPath;
  }

  TranslationUnit* root = nullptr;
  int res = parse(parsePath.c_str(), &root);
  if (!tmpPath.empty()) std::remove(tmpPath.c_str());
  if (res != 0) {
    std::cerr << "Parse error\n";
    return res;
  }

  cc98::ir::IRGen irgen(cfg.target == "rv64");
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
  if (cfg.emitJSON) {
    size_t initialInsts = countModuleInsts(*mod);
    std::ostringstream oss;
    cc98::ir::printModule(*mod, oss);
    allPasses.push_back({"irgen", initialInsts, initialInsts, true, oss.str()});
  }

  if (cfg.optLevel >= 1) {
    cc98::opt::PassManager pm;
    pm.setPrintAfterAll(cfg.printAfterAll);
    pm.setVerifyAfterEach(true);
    pm.setCaptureSnapshots(cfg.emitJSON);

    pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
    pm.addPass(std::make_unique<cc98::opt::SROAPass>());
    pm.addPass(std::make_unique<cc98::opt::Mem2RegPass>());
    pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
    pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());

    if (cfg.optLevel >= 2) {
      pm.addPass(std::make_unique<cc98::opt::LICMPass>());
      pm.addPass(std::make_unique<cc98::opt::InlinePass>());
      pm.addPass(std::make_unique<cc98::opt::SROAPass>());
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

    if (cfg.optLevel >= 3) {
      pm.addPass(std::make_unique<cc98::opt::TREPass>());
      pm.addPass(std::make_unique<cc98::opt::InlinePass>(64, /*allowSelfInline=*/true, /*maxSelfUnrolls=*/2));
      pm.addPass(std::make_unique<cc98::opt::SROAPass>());
      pm.addPass(std::make_unique<cc98::opt::Mem2RegPass>());
      pm.addPass(std::make_unique<cc98::opt::SCCPPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
      pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
      pm.addPass(std::make_unique<cc98::opt::LoopRotatePass>());
      pm.addPass(std::make_unique<cc98::opt::IVSRPass>());
      pm.addPass(std::make_unique<cc98::opt::LoopUnrollPass>());
      pm.addPass(std::make_unique<cc98::opt::GVNPass>());
      pm.addPass(std::make_unique<cc98::opt::IfConvertPass>());
      pm.addPass(std::make_unique<cc98::opt::ConstFoldDCEPass>());
      pm.addPass(std::make_unique<cc98::opt::SimplifyCFGPass>());
    }

    if (!pm.run(*mod)) return 1;
    for (const auto& r : pm.records()) allPasses.push_back(r);

    if (cfg.passStats) {
      std::cerr << "=== Pass Statistics (-O" << cfg.optLevel << ") ===\n";
      for (const auto& rec : pm.records()) {
        std::cerr << "  " << rec.passName << ": " << rec.instsBefore << " -> " << rec.instsAfter
                  << " insts" << (rec.changed ? " (changed)" : "") << "\n";
      }
    }
  }

  if (cfg.emitIR) {
    cc98::ir::printModule(*mod, out);
    return 0;
  }
  if (cfg.emitCFG) {
    cc98::ir::exportCFG(*mod, out);
    return 0;
  }
  if (cfg.emitJSON) {
    std::ostringstream asmBuf;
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
        if (cfg.optLevel >= 1) copyCoalesce.run(*fn);
        if (cfg.optLevel >= 2) blockLayout.run(*fn);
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
    if (cfg.target == "x86_64") {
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

    out << "{\n"
        << "  \"target\": \"" << cc98::ir::escapeJson(cfg.target) << "\",\n"
        << "  \"optLevel\": " << cfg.optLevel << ",\n"
        << "  \"passes\": [\n";
    for (size_t i = 0; i < allPasses.size(); ++i) {
      const auto& p = allPasses[i];
      out << "    {\"name\": \"" << cc98::ir::escapeJson(p.passName)
          << "\", \"instsBefore\": " << p.instsBefore << ", \"instsAfter\": " << p.instsAfter
          << ", \"changed\": " << (p.changed ? "true" : "false") << ", \"ir\": \""
          << cc98::ir::escapeJson(p.irSnapshot) << "\"}" << (i + 1 < allPasses.size() ? "," : "")
          << "\n";
    }
    out << "  ],\n"
        << "  \"cfg\": " << ssaCfgJson.str() << ",\n"
        << "  \"regalloc\": [\n";
    for (size_t fi = 0; fi < regallocs.size(); ++fi) {
      const auto& entry = regallocs[fi];
      out << "    {\"name\": \"" << cc98::ir::escapeJson(entry.name)
          << "\", \"numRegs\": " << entry.numRegs << ", \"inRegs\": " << entry.ra.regOf.size()
          << ", \"spilled\": " << entry.ra.spilled.size() << ", \"intervals\": [\n";
      for (size_t ii = 0; ii < entry.ra.intervals.size(); ++ii) {
        const auto& iv = entry.ra.intervals[ii];
        auto rit = entry.ra.regOf.find(iv.vreg);
        std::string regStr = (rit != entry.ra.regOf.end()) ? entry.regNames[rit->second] : "SPILL";
        out << "      {\"vreg\": " << iv.vreg << ", \"start\": " << iv.start
            << ", \"end\": " << iv.end << ", \"segments\": " << iv.segments
            << ", \"crossesCall\": " << (iv.crossesCall ? "true" : "false") << ", \"reg\": \""
            << cc98::ir::escapeJson(regStr) << "\"}"
            << (ii + 1 < entry.ra.intervals.size() ? "," : "") << "\n";
      }
      out << "    ]}" << (fi + 1 < regallocs.size() ? "," : "") << "\n";
    }
    out << "  ],\n"
        << "  \"asm\": \"" << cc98::ir::escapeJson(asmBuf.str()) << "\"\n"
        << "}\n";
    return 0;
  }

  cc98::opt::PhiElimPass phiElim;
  cc98::opt::CopyCoalescePass copyCoalesce;
  cc98::opt::BlockLayoutPass blockLayout;
  for (auto& fn : mod->functions) {
    if (!fn->isDecl) {
      phiElim.run(*fn);
      if (cfg.optLevel >= 1) copyCoalesce.run(*fn);
      if (cfg.optLevel >= 2) blockLayout.run(*fn);
      fn->rebuildCFG();
    }
  }
  if (cfg.target == "x86_64") {
    cc98::backend::x86_64::X86CodeGen codegen;
    codegen.setDumpRegAlloc(cfg.dumpRegAlloc);
    codegen.emitModule(*mod, out);
  } else {
    cc98::backend::rv64::RV64CodeGen codegen;
    codegen.setDumpRegAlloc(cfg.dumpRegAlloc);
    codegen.emitModule(*mod, out);
  }
  return 0;
}

int main(int argc, char** argv) {
  std::string progBase = fs::path(argv[0]).filename().string();
  bool isDriver = (progBase == "cc98" || progBase.rfind("cc98-", 0) == 0);

  CompileConfig cfg;
  cfg.builtinIncDir = detectBuiltinIncludeDir(argv[0]);

  std::string outPath;
  std::string forcedLang;
  bool modeE = false;
  bool modeS = false;
  bool modeC = false;
  bool emitDep = false;
  std::string depFile;
  std::string depTarget;
  bool linkShared = false;
  bool linkPieExplicit = false;

  struct LinkItem {
    bool isFile = false;
    std::string val;
  };
  std::vector<LinkItem> linkItems;
  std::vector<std::string> inputFiles;
  std::vector<std::string> extraLinkFlags;

  auto nextArg = [&](int& i, const char* flag) -> std::string {
    if (i + 1 >= argc) {
      std::cerr << "error: missing argument after '" << flag << "'\n";
      std::exit(1);
    }
    return argv[++i];
  };

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-h" || a == "--help") {
      printUsage(argv[0]);
      return 0;
    }
    if (a == "--version") {
      std::cout << "cc98 (C99 self-contained optimizing compiler, x86_64 & rv64)\n";
      return 0;
    }
    if (a == "-v" && argc == 2) {
      std::cerr << "cc98 version 1.0 (target: x86_64-pc-linux-gnu / riscv64-linux-gnu)\n";
      return 0;
    }
    if (a == "-E") {
      modeE = true;
    } else if (a == "-S") {
      modeS = true;
    } else if (a == "-c") {
      modeC = true;
    } else if (a == "-o") {
      outPath = nextArg(i, "-o");
    } else if (a.rfind("-o", 0) == 0 && a.size() > 2) {
      outPath = a.substr(2);
    } else if (a == "-O" || a == "-O1" || a == "-Og") {
      cfg.optLevel = 1;
    } else if (a == "-O0") {
      cfg.optLevel = 0;
    } else if (a == "-O2" || a == "-Os") {
      cfg.optLevel = 2;
    } else if (a == "-O3" || a == "-Ofast") {
      cfg.optLevel = 3;
    } else if (a.rfind("-O", 0) == 0 && a.size() > 2 && std::isdigit(static_cast<unsigned char>(a[2]))) {
      cfg.optLevel = std::min(3, std::max(0, std::stoi(a.substr(2))));
    } else if (a == "-I" || a == "-isystem" || a == "-iquote") {
      cfg.includeDirs.push_back(nextArg(i, a.c_str()));
    } else if (a.rfind("-I", 0) == 0 && a.size() > 2) {
      cfg.includeDirs.push_back(a.substr(2));
    } else if (a == "-D") {
      cfg.defineMacros.push_back(nextArg(i, "-D"));
    } else if (a.rfind("-D", 0) == 0 && a.size() > 2) {
      cfg.defineMacros.push_back(a.substr(2));
    } else if (a == "-U") {
      cfg.undefMacros.push_back(nextArg(i, "-U"));
    } else if (a.rfind("-U", 0) == 0 && a.size() > 2) {
      cfg.undefMacros.push_back(a.substr(2));
    } else if (a == "--target") {
      cfg.target = nextArg(i, "--target");
    } else if (a.rfind("--target=", 0) == 0) {
      cfg.target = a.substr(9);
    } else if (a == "--preprocess" || a == "--builtin-cpp") {
      cfg.preprocess = true;
    } else if (a == "--gcc-cpp") {
      cfg.preprocess = true;
      cfg.useGccCpp = true;
    } else if (a == "--nostdinc" || a == "-nostdinc") {
      cfg.nostdinc = true;
    } else if (a == "--emit-ir") {
      cfg.emitIR = true;
    } else if (a == "--emit-cfg") {
      cfg.emitCFG = true;
    } else if (a == "--emit-json") {
      cfg.emitJSON = true;
    } else if (a == "--print-after-all") {
      cfg.printAfterAll = true;
    } else if (a == "--pass-stats") {
      cfg.passStats = true;
    } else if (a == "--dump-regalloc") {
      cfg.dumpRegAlloc = true;
    } else if (a == "-x") {
      forcedLang = nextArg(i, "-x");
    } else if (a == "-MD" || a == "-MMD") {
      emitDep = true;
    } else if (a == "-MP") {
      // Dependency phony targets flag - accepted cleanly
    } else if (a == "-MF") {
      depFile = nextArg(i, "-MF");
    } else if (a == "-MT" || a == "-MQ") {
      depTarget = nextArg(i, a.c_str());
    } else if (a == "-l") {
      linkItems.push_back({false, "-l" + nextArg(i, "-l")});
    } else if (a.rfind("-l", 0) == 0 && a.size() > 2) {
      linkItems.push_back({false, a});
    } else if (a == "-L") {
      extraLinkFlags.push_back("-L" + nextArg(i, "-L"));
    } else if (a.rfind("-L", 0) == 0 && a.size() > 2) {
      extraLinkFlags.push_back(a);
    } else if (a.rfind("-Wl,", 0) == 0) {
      linkItems.push_back({false, a});
    } else if (a == "-pthread" || a == "-rdynamic" || a == "-static" || a == "-s") {
      extraLinkFlags.push_back(a);
    } else if (a == "-shared") {
      linkShared = true;
      extraLinkFlags.push_back(a);
    } else if (a == "-pie" || a == "-no-pie") {
      linkPieExplicit = true;
      extraLinkFlags.push_back(a);
    } else if (a == "-fPIC" || a == "-fpic") {
      extraLinkFlags.push_back(a);
    } else if (a == "-g" || a.rfind("-g", 0) == 0 || a == "-w" || a == "-pedantic" ||
               a == "-pedantic-errors" || a == "-ansi" || a == "-pipe" || a == "-v" ||
               a.rfind("-std=", 0) == 0 || a.rfind("-W", 0) == 0 || a.rfind("-f", 0) == 0 ||
               a.rfind("-m", 0) == 0) {
      // Standard GCC warning, language-standard, debug, codegen, and target-tuning flags
    } else if (!a.empty() && a[0] == '-' && a != "-") {
      std::cerr << "error: unrecognized option '" << a << "'\n";
      printUsage(argv[0]);
      return 1;
    } else {
      inputFiles.push_back(a);
      linkItems.push_back({true, a});
    }
  }

  if (inputFiles.empty()) {
    std::cerr << "error: no input file\n";
    return 1;
  }
  if (cfg.target != "x86_64" && cfg.target != "rv64") {
    std::cerr << "error: unsupported target '" << cfg.target << "' (expected x86_64 or rv64)\n";
    return 1;
  }

  auto writeDepIfNeeded = [&](const std::string& srcFile, const std::string& objOut) {
    if (!emitDep && depFile.empty()) return;
    std::string df = depFile;
    if (df.empty()) {
      fs::path p = objOut.empty() ? fs::path(srcFile).filename() : fs::path(objOut);
      p.replace_extension(".d");
      df = p.string();
    }
    std::string dt = depTarget.empty() ? objOut : depTarget;
    std::ofstream ofs(df);
    if (ofs) ofs << dt << ": " << srcFile << "\n";
  };

  // 1. Preprocess-only mode (-E)
  if (modeE) {
    std::ofstream fout;
    std::ostream* out = &std::cout;
    if (!outPath.empty() && outPath != "-") {
      fout.open(outPath);
      if (!fout) {
        std::cerr << "Cannot open file " << outPath << " for writing\n";
        return 1;
      }
      out = &fout;
    }
    for (const auto& f : inputFiles) {
      std::string ppText;
      if (preprocessToString(f, cfg, ppText) != 0) return 1;
      *out << ppText;
    }
    return 0;
  }

  // 2. Legacy / single-file assembly or IR/CFG/JSON emission mode
  bool specialEmit = cfg.emitIR || cfg.emitCFG || cfg.emitJSON;
  if (specialEmit || modeS || (!isDriver && !modeC && inputFiles.size() == 1)) {
    if (isDriver || modeS) cfg.preprocess = true;
    for (size_t idx = 0; idx < inputFiles.size(); ++idx) {
      std::string curOut = outPath;
      if (curOut.empty() && modeS) {
        fs::path p = fs::path(inputFiles[idx]).filename();
        p.replace_extension(".s");
        curOut = p.string();
      }
      std::ofstream fout;
      std::ostream* out = &std::cout;
      if (!curOut.empty() && curOut != "-") {
        fout.open(curOut);
        if (!fout) {
          std::cerr << "Cannot open file " << curOut << " for writing\n";
          return 1;
        }
        out = &fout;
      }
      int rc = compileCFileToStream(inputFiles[idx], cfg, static_cast<int>(idx), *out);
      if (rc != 0) return rc;
      writeDepIfNeeded(inputFiles[idx], curOut);
    }
    return 0;
  }

  auto isAsmExt = [&](const std::string& path) {
    if (forcedLang == "assembler") return true;
    std::string ext = fs::path(path).extension().string();
    return ext == ".s" || ext == ".S";
  };
  auto isCExt = [&](const std::string& path) {
    if (forcedLang == "c") return true;
    std::string ext = fs::path(path).extension().string();
    return ext == ".c" || ext == ".cmm" || ext == ".i";
  };

  std::string ccDriver = (cfg.target == "rv64") ? "riscv64-linux-gnu-gcc" : "gcc";

  // 3. Compile-and-assemble mode (-c -> .o)
  if (modeC) {
    cfg.preprocess = true;
    if (!outPath.empty() && inputFiles.size() > 1) {
      std::cerr << "error: cannot specify -o with -c and multiple input files\n";
      return 1;
    }
    for (size_t idx = 0; idx < inputFiles.size(); ++idx) {
      const std::string& inFile = inputFiles[idx];
      std::string objOut = outPath;
      if (objOut.empty()) {
        fs::path p = fs::path(inFile).filename();
        p.replace_extension(".o");
        objOut = p.string();
      }
      if (isCExt(inFile)) {
        std::string tmpAsm =
            "/tmp/cc98_asm_" + std::to_string(getpid()) + "_" + std::to_string(idx) + ".s";
        {
          std::ofstream asmOut(tmpAsm);
          if (!asmOut) {
            std::cerr << "error: cannot open temp assembly " << tmpAsm << "\n";
            return 1;
          }
          int rc = compileCFileToStream(inFile, cfg, static_cast<int>(idx), asmOut);
          if (rc != 0) {
            std::remove(tmpAsm.c_str());
            return rc;
          }
        }
        std::string cmd = (cfg.target == "x86_64")
                              ? ("as --64 " + shellQuote(tmpAsm) + " -o " + shellQuote(objOut))
                              : (ccDriver + " -c " + shellQuote(tmpAsm) + " -o " + shellQuote(objOut));
        int rc = std::system(cmd.c_str());
        std::remove(tmpAsm.c_str());
        if (rc != 0) return 1;
        writeDepIfNeeded(inFile, objOut);
      } else if (isAsmExt(inFile)) {
        std::string cmd = ccDriver + " -c " + shellQuote(inFile) + " -o " + shellQuote(objOut);
        if (std::system(cmd.c_str()) != 0) return 1;
      } else {
        std::cerr << "error: unsupported input for -c: " << inFile << "\n";
        return 1;
      }
    }
    return 0;
  }

  // 4. Full driver compile + link mode (e.g. `cc98 -O2 a.c b.c -lm -o app`)
  cfg.preprocess = true;
  std::string finalOut = outPath.empty() ? "a.out" : outPath;
  std::vector<std::string> tempAsms;
  auto cleanupTemps = [&]() {
    for (const auto& t : tempAsms) std::remove(t.c_str());
  };

  std::string linkCmd = ccDriver;
  if (!linkShared && !linkPieExplicit) linkCmd += " -no-pie";
  for (const auto& f : extraLinkFlags) linkCmd += " " + shellQuote(f);

  int unitIdx = 0;
  for (const auto& item : linkItems) {
    if (!item.isFile) {
      linkCmd += " " + shellQuote(item.val);
      continue;
    }
    if (isCExt(item.val)) {
      std::string tmpAsm =
          "/tmp/cc98_link_" + std::to_string(getpid()) + "_" + std::to_string(unitIdx) + ".s";
      tempAsms.push_back(tmpAsm);
      {
        std::ofstream asmOut(tmpAsm);
        if (!asmOut) {
          cleanupTemps();
          return 1;
        }
        int rc = compileCFileToStream(item.val, cfg, unitIdx++, asmOut);
        if (rc != 0) {
          cleanupTemps();
          return rc;
        }
      }
      linkCmd += " " + shellQuote(tmpAsm);
      writeDepIfNeeded(item.val, finalOut);
    } else {
      linkCmd += " " + shellQuote(item.val);
    }
  }
  linkCmd += " -o " + shellQuote(finalOut);

  int linkRc = std::system(linkCmd.c_str());
  cleanupTemps();
  return linkRc == 0 ? 0 : 1;
}
