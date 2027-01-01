#include <fstream>
#include <getopt.h>
#include <iostream>
#include <memory>
#include <string>

#include "ast.hpp"
#include "ir.hpp"
#include "irgen.hpp"
#include "parser.tab.hpp"
#include "x86_64/codegen.hpp"

static void printUsage(const char* prog) {
  std::cout << "Usage: " << prog << " [options] <input file>\n"
            << "Options:\n"
            << "  -o <file>      Write output to <file>\n"
            << "  --emit-ir      Emit textual SSA-ready IR\n"
            << "  --emit-cfg     Emit Graphviz .dot control flow graph\n"
            << "  -h, --help     Show this help message\n";
}

int main(int argc, char** argv) {
  std::string outPath;
  bool emitIR = false;
  bool emitCFG = false;

  static struct option longOpts[] = {
      {"emit-ir", no_argument, nullptr, 1001},
      {"emit-cfg", no_argument, nullptr, 1002},
      {"help", no_argument, nullptr, 'h'},
      {nullptr, 0, nullptr, 0},
  };

  int opt;
  while ((opt = getopt_long(argc, argv, "o:h", longOpts, nullptr)) != -1) {
    switch (opt) {
      case 'o':
        outPath = optarg;
        break;
      case 1001:
        emitIR = true;
        break;
      case 1002:
        emitCFG = true;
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
    std::cerr << "IR verification failed\n";
    return 1;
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
    cc98::backend::x86_64::X86CodeGen codegen;
    codegen.emitModule(*mod, *out);
  }

  return 0;
}
