#pragma once

#include <cstdlib>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "ir.hpp"

namespace cc98::opt {

class Pass {
 public:
  virtual ~Pass() = default;
  virtual const char* name() const = 0;
  virtual bool run(ir::Function& fn) { return false; }
  virtual bool runModule(ir::Module& mod) {
    bool changed = false;
    for (auto& fn : mod.functions) {
      if (fn->isDecl) continue;
      if (run(*fn)) {
        changed = true;
        fn->rebuildCFG();
      }
    }
    return changed;
  }
};

struct PassRecord {
  std::string passName;
  size_t instsBefore = 0;
  size_t instsAfter = 0;
  bool changed = false;
  std::string irSnapshot;
};

class PassManager {
 public:
  void addPass(std::unique_ptr<Pass> pass) { passes_.push_back(std::move(pass)); }

  void setPrintAfterAll(bool v) { printAfterAll_ = v; }
  void setVerifyAfterEach(bool v) { verifyAfterEach_ = v; }
  void setCaptureSnapshots(bool v) { captureSnapshots_ = v; }

  const std::vector<PassRecord>& records() const { return records_; }

  // Return success. Per-pass changes are reported independently in records().
  bool run(ir::Module& mod) {
    records_.clear();

    // Debugging aid: CC98_DISABLE_PASSES=gvn,licm skips the named passes
    std::string disabled;
    if (const char* env = std::getenv("CC98_DISABLE_PASSES")) disabled = std::string(",") + env + ",";
    for (auto& pass : passes_) {
      if (!disabled.empty() && disabled.find(std::string(",") + pass->name() + ",") != std::string::npos) continue;
      size_t before = countInsts(mod);
      bool changed = pass->runModule(mod);
      size_t after = countInsts(mod);
      std::string snap;
      if (captureSnapshots_) {
        std::ostringstream oss;
        ir::printModule(mod, oss);
        snap = oss.str();
      }
      records_.push_back({pass->name(), before, after, changed, std::move(snap)});

      if (printAfterAll_) {
        std::cerr << "; *** IR Dump After " << pass->name() << " (" << before << " -> " << after
                  << " insts) ***\n";
        ir::printModule(mod, std::cerr);
      }

      if (verifyAfterEach_) {
        if (!ir::verifyModule(mod, std::cerr)) {
          std::cerr << "[PassManager] IR verification failed after pass: " << pass->name() << "\n";
          return false;
        }
      }
    }
    return true;
  }

 private:
  static size_t countInsts(const ir::Module& mod) {
    size_t n = 0;
    for (const auto& fn : mod.functions) {
      if (fn->isDecl) continue;
      for (const auto& bb : fn->blocks) n += bb->insts.size();
    }
    return n;
  }

  std::vector<std::unique_ptr<Pass>> passes_;
  std::vector<PassRecord> records_;
  bool printAfterAll_ = false;
  bool verifyAfterEach_ = true;
  bool captureSnapshots_ = false;
};

}  // namespace cc98::opt
