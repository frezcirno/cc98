#pragma once

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cc98::frontend {

struct PreprocessorOptions {
  std::vector<std::string> includeDirs;
  std::vector<std::string> systemIncludeDirs;
  std::vector<std::string> defines;  // "NAME" or "NAME=VALUE"
  std::vector<std::string> undefs;   // "NAME"
  std::string target = "x86_64";
  bool nostdinc = false;
};

class Preprocessor {
 public:
  explicit Preprocessor(PreprocessorOptions opts) : opts_(std::move(opts)) { initPredefined(); }

  std::string processFile(const std::string& path) {
    std::vector<Tok> out;
    processFileImpl(path, path, 0, out);
    return renderTokens(out);
  }

 private:
  enum class TokKind { Ident, Number, String, Char, Punct, Newline };

  struct Tok {
    TokKind kind = TokKind::Punct;
    std::string text;
    std::string file;
    int line = 1;
    bool leadingSpace = false;
    bool atBol = false;
    std::unordered_set<std::string> hideset;
  };

  struct Macro {
    std::string name;
    bool isFunc = false;
    bool isVariadic = false;
    std::string vaName = "__VA_ARGS__";
    std::vector<std::string> params;
    std::vector<Tok> body;
  };

  struct CondFrame {
    bool parentActive = true;
    bool branchTaken = false;
    bool active = true;
  };

  struct Val {
    uint64_t u = 0;
    bool isUnsigned = false;
  };

  PreprocessorOptions opts_;
  std::unordered_map<std::string, Macro> macros_;
  std::unordered_map<std::string, std::vector<std::optional<Macro>>> macroStack_;
  std::unordered_set<std::string> pragmaOnce_;
  int counter_ = 0;

  void defineSimple(const std::string& name, const std::string& valText) {
    Macro m;
    m.name = name;
    m.isFunc = false;
    if (!valText.empty()) {
      auto toks = lexSource(valText, "<builtin>", 1);
      for (auto& t : toks) {
        if (t.kind != TokKind::Newline) m.body.push_back(std::move(t));
      }
    }
    macros_[name] = std::move(m);
  }

  void initPredefined() {
    defineSimple("__STDC__", "1");
    defineSimple("__STDC_HOSTED__", "1");
    defineSimple("__STDC_VERSION__", "199901L");
    defineSimple("__STDC_NO_ATOMICS__", "1");
    defineSimple("__STDC_NO_COMPLEX__", "1");
    defineSimple("__STDC_NO_VLA__", "1");
    defineSimple("__cc98__", "1");
    defineSimple("__LP64__", "1");
    defineSimple("_LP64", "1");
    defineSimple("__linux__", "1");
    defineSimple("__linux", "1");
    defineSimple("__unix__", "1");
    defineSimple("__ELF__", "1");
    defineSimple("__CHAR_BIT__", "8");
    defineSimple("__SIZEOF_SHORT__", "2");
    defineSimple("__SIZEOF_INT__", "4");
    defineSimple("__SIZEOF_LONG__", "8");
    defineSimple("__SIZEOF_LONG_LONG__", "8");
    defineSimple("__SIZEOF_POINTER__", "8");
    defineSimple("__SIZEOF_SIZE_T__", "8");
    defineSimple("__SIZEOF_PTRDIFF_T__", "8");
    defineSimple("__SIZEOF_FLOAT__", "4");
    defineSimple("__SIZEOF_DOUBLE__", "8");
    defineSimple("__SIZEOF_LONG_DOUBLE__", "8");
    defineSimple("__SIZE_TYPE__", "unsigned long");
    defineSimple("__PTRDIFF_TYPE__", "long");
    defineSimple("__INTPTR_TYPE__", "long");
    defineSimple("__UINTPTR_TYPE__", "unsigned long");
    defineSimple("__INTMAX_TYPE__", "long");
    defineSimple("__UINTMAX_TYPE__", "unsigned long");
    defineSimple("__WCHAR_TYPE__", "int");
    defineSimple("__WINT_TYPE__", "unsigned int");
    defineSimple("__ORDER_LITTLE_ENDIAN__", "1234");
    defineSimple("__ORDER_BIG_ENDIAN__", "4321");
    defineSimple("__ORDER_PDP_ENDIAN__", "3412");
    defineSimple("__BYTE_ORDER__", "1234");
    defineSimple("__SCHAR_MAX__", "127");
    defineSimple("__SHRT_MAX__", "32767");
    defineSimple("__INT_MAX__", "2147483647");
    defineSimple("__LONG_MAX__", "9223372036854775807L");
    defineSimple("__LONG_LONG_MAX__", "9223372036854775807LL");
    defineSimple("__INT8_TYPE__", "signed char");
    defineSimple("__UINT8_TYPE__", "unsigned char");
    defineSimple("__INT16_TYPE__", "short");
    defineSimple("__UINT16_TYPE__", "unsigned short");
    defineSimple("__INT32_TYPE__", "int");
    defineSimple("__UINT32_TYPE__", "unsigned int");
    defineSimple("__INT64_TYPE__", "long");
    defineSimple("__UINT64_TYPE__", "unsigned long");
    defineSimple("__UINT8_MAX__", "255");
    defineSimple("__UINT16_MAX__", "65535");
    defineSimple("__UINT32_MAX__", "4294967295U");
    defineSimple("__UINT64_MAX__", "18446744073709551615UL");
    defineSimple("__FLT_RADIX__", "2");
    defineSimple("__FLT_MANT_DIG__", "24");
    defineSimple("__DBL_MANT_DIG__", "53");
    defineSimple("__LDBL_MANT_DIG__", "53");
    defineSimple("__FLT_DIG__", "6");
    defineSimple("__DBL_DIG__", "15");
    defineSimple("__LDBL_DIG__", "15");

    if (opts_.target == "rv64") {
      defineSimple("__riscv", "1");
      defineSimple("__riscv_xlen", "64");
      defineSimple("__riscv_flen", "64");
      defineSimple("__riscv_float_abi_double", "1");
    } else {
      defineSimple("__x86_64__", "1");
      defineSimple("__x86_64", "1");
      defineSimple("__amd64__", "1");
      defineSimple("__amd64", "1");
    }

    for (const auto& d : opts_.defines) {
      size_t eq = d.find('=');
      if (eq == std::string::npos) {
        defineSimple(d, "1");
      } else {
        defineSimple(d.substr(0, eq), d.substr(eq + 1));
      }
    }
    for (const auto& u : opts_.undefs) {
      macros_.erase(u);
    }
  }

  static std::string readFileBytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) throw std::runtime_error("cannot open '" + path + "'");
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
  }

  // Phase 2 + Phase 3: Line splicing + comment stripping + pp-tokenization
  static std::vector<Tok> lexSource(const std::string& raw, const std::string& filename, int startLine) {
    // Normalize CRLF -> LF and build physical line map through backslash-newline splicing
    std::string s;
    std::vector<int> lineAt;
    s.reserve(raw.size() + 1);
    lineAt.reserve(raw.size() + 1);

    int curLine = startLine;
    for (size_t i = 0; i < raw.size(); ++i) {
      if (raw[i] == '\r') {
        if (i + 1 < raw.size() && raw[i + 1] == '\n') continue;
        s.push_back('\n');
        lineAt.push_back(curLine++);
        continue;
      }
      if (raw[i] == '\\') {
        if (i + 1 < raw.size() && raw[i + 1] == '\n') {
          ++curLine;
          ++i;
          continue;
        }
        if (i + 2 < raw.size() && raw[i + 1] == '\r' && raw[i + 2] == '\n') {
          ++curLine;
          i += 2;
          continue;
        }
      }
      s.push_back(raw[i]);
      lineAt.push_back(curLine);
      if (raw[i] == '\n') ++curLine;
    }
    lineAt.push_back(curLine);

    std::vector<Tok> toks;
    bool bol = true;
    bool space = false;
    size_t i = 0;
    const size_t n = s.size();

    auto isIdentStart = [](unsigned char c) { return std::isalpha(c) || c == '_' || c == '$'; };
    auto isIdentCont = [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '$'; };

    while (i < n) {
      unsigned char c = static_cast<unsigned char>(s[i]);
      int ln = lineAt[i];

      if (c == '\n') {
        toks.push_back({TokKind::Newline, "\n", filename, ln, space, bol, {}});
        bol = true;
        space = false;
        ++i;
        continue;
      }
      if (c == ' ' || c == '\t' || c == '\v' || c == '\f') {
        space = true;
        ++i;
        continue;
      }
      // Line comment //
      if (c == '/' && i + 1 < n && s[i + 1] == '/') {
        space = true;
        i += 2;
        while (i < n && s[i] != '\n') ++i;
        continue;
      }
      // Block comment /* ... */
      if (c == '/' && i + 1 < n && s[i + 1] == '*') {
        space = true;
        i += 2;
        while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) ++i;
        if (i + 1 >= n) throw std::runtime_error(filename + ":" + std::to_string(ln) + ": unterminated /* comment");
        i += 2;
        continue;
      }
      // Wide or normal string/char literal
      if (c == '"' || c == '\'' || (c == 'L' && i + 1 < n && (s[i + 1] == '"' || s[i + 1] == '\''))) {
        size_t start = i;
        char quote = static_cast<char>(c);
        if (c == 'L') {
          ++i;
          quote = s[i];
        }
        ++i;
        while (i < n && s[i] != quote) {
          if (s[i] == '\\' && i + 1 < n) {
            i += 2;
          } else if (s[i] == '\n') {
            break;
          } else {
            ++i;
          }
        }
        if (i < n && s[i] == quote) ++i;
        toks.push_back({quote == '"' ? TokKind::String : TokKind::Char,
                        s.substr(start, i - start),
                        filename,
                        ln,
                        space,
                        bol,
                        {}});
        bol = false;
        space = false;
        continue;
      }
      // pp-number: digit or '.' followed by digit
      if (std::isdigit(c) || (c == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(s[i + 1])))) {
        size_t start = i++;
        while (i < n) {
          unsigned char d = static_cast<unsigned char>(s[i]);
          if ((d == 'e' || d == 'E' || d == 'p' || d == 'P') && i + 1 < n &&
              (s[i + 1] == '+' || s[i + 1] == '-')) {
            i += 2;
          } else if (std::isalnum(d) || d == '_' || d == '.') {
            ++i;
          } else {
            break;
          }
        }
        toks.push_back({TokKind::Number, s.substr(start, i - start), filename, ln, space, bol, {}});
        bol = false;
        space = false;
        continue;
      }
      // Identifier
      if (isIdentStart(c)) {
        size_t start = i++;
        while (i < n && isIdentCont(static_cast<unsigned char>(s[i]))) ++i;
        toks.push_back({TokKind::Ident, s.substr(start, i - start), filename, ln, space, bol, {}});
        bol = false;
        space = false;
        continue;
      }
      // Multi-char punctuators
      static const char* const kPunct3[] = {"...", "<<=", ">>="};
      static const char* const kPunct2[] = {"->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&",
                                            "||", "*=", "/=", "%=", "+=", "-=", "&=", "^=", "|=", "##"};
      std::string p;
      if (i + 3 <= n) {
        std::string sub3 = s.substr(i, 3);
        for (const char* k : kPunct3) {
          if (sub3 == k) {
            p = sub3;
            break;
          }
        }
      }
      if (p.empty() && i + 2 <= n) {
        std::string sub2 = s.substr(i, 2);
        for (const char* k : kPunct2) {
          if (sub2 == k) {
            p = sub2;
            break;
          }
        }
      }
      if (p.empty()) p = s.substr(i, 1);
      i += p.size();
      toks.push_back({TokKind::Punct, p, filename, ln, space, bol, {}});
      bol = false;
      space = false;
    }

    if (toks.empty() || toks.back().kind != TokKind::Newline) {
      toks.push_back({TokKind::Newline, "\n", filename, curLine, false, bol, {}});
    }
    return toks;
  }

  std::string resolveInclude(const std::string& header, bool angled, const std::string& curFile) const {
    namespace fs = std::filesystem;
    std::vector<std::string> dirs;
    if (!angled && !curFile.empty() && curFile[0] != '<') {
      fs::path p(curFile);
      if (p.has_parent_path()) dirs.push_back(p.parent_path().string());
      else dirs.push_back(".");
    }
    for (const auto& d : opts_.includeDirs) dirs.push_back(d);
    if (!opts_.nostdinc) {
      for (const auto& d : opts_.systemIncludeDirs) dirs.push_back(d);
    }
    for (const auto& d : dirs) {
      fs::path cand = fs::path(d) / header;
      std::error_code ec;
      if (fs::exists(cand, ec) && !fs::is_directory(cand, ec)) {
        return cand.lexically_normal().string();
      }
    }
    if (fs::path(header).is_absolute()) {
      std::error_code ec;
      if (fs::exists(header, ec)) return header;
    }
    throw std::runtime_error(curFile + ": fatal error: '" + header + "' file not found");
  }

  void processFileImpl(const std::string& realPath, const std::string& displayFile, int depth,
                       std::vector<Tok>& out) {
    if (depth > 64) throw std::runtime_error(displayFile + ": #include nested too deeply");
    std::error_code ec;
    std::string canon = std::filesystem::weakly_canonical(realPath, ec).string();
    if (canon.empty()) canon = realPath;
    if (pragmaOnce_.count(canon)) return;

    std::string raw = readFileBytes(realPath);
    std::vector<Tok> toks = lexSource(raw, displayFile, 1);

    std::vector<CondFrame> conds;
    auto isActive = [&]() { return conds.empty() || conds.back().active; };

    std::vector<Tok> activeChunk;
    auto flushActive = [&]() {
      if (activeChunk.empty()) return;
      auto expanded = expandSequence(activeChunk, /*inIfExpr=*/false);
      for (auto& t : expanded) out.push_back(std::move(t));
      activeChunk.clear();
    };

    size_t i = 0;
    const size_t n = toks.size();
    while (i < n) {
      if (toks[i].atBol && toks[i].kind == TokKind::Punct && toks[i].text == "#") {
        int dirLine = toks[i].line;
        ++i;
        std::vector<Tok> lineToks;
        while (i < n && toks[i].kind != TokKind::Newline) {
          lineToks.push_back(toks[i++]);
        }
        if (i < n && toks[i].kind == TokKind::Newline) ++i;

        if (lineToks.empty()) continue;  // null directive
        std::string cmd = lineToks[0].text;

        // Conditional directives are always interpreted even in inactive branches
        if (cmd == "ifdef" || cmd == "ifndef") {
          flushActive();
          bool parent = isActive();
          bool cond = false;
          if (parent && lineToks.size() >= 2 && lineToks[1].kind == TokKind::Ident) {
            bool def = isMacroDefined(lineToks[1].text);
            cond = (cmd == "ifdef") ? def : !def;
          }
          conds.push_back({parent, parent && cond, parent && cond});
          continue;
        }
        if (cmd == "if") {
          flushActive();
          bool parent = isActive();
          bool cond = false;
          if (parent) {
            std::vector<Tok> expr(lineToks.begin() + 1, lineToks.end());
            cond = evalIfExpr(expr, displayFile, dirLine);
          }
          conds.push_back({parent, parent && cond, parent && cond});
          continue;
        }
        if (cmd == "elif") {
          flushActive();
          if (conds.empty()) throw std::runtime_error(displayFile + ":" + std::to_string(dirLine) + ": #elif without #if");
          auto& f = conds.back();
          if (!f.parentActive || f.branchTaken) {
            f.active = false;
          } else {
            std::vector<Tok> expr(lineToks.begin() + 1, lineToks.end());
            bool cond = evalIfExpr(expr, displayFile, dirLine);
            f.active = cond;
            if (cond) f.branchTaken = true;
          }
          continue;
        }
        if (cmd == "else") {
          flushActive();
          if (conds.empty()) throw std::runtime_error(displayFile + ":" + std::to_string(dirLine) + ": #else without #if");
          auto& f = conds.back();
          f.active = f.parentActive && !f.branchTaken;
          f.branchTaken = true;
          continue;
        }
        if (cmd == "endif") {
          flushActive();
          if (conds.empty()) throw std::runtime_error(displayFile + ":" + std::to_string(dirLine) + ": #endif without #if");
          conds.pop_back();
          continue;
        }

        if (!isActive()) continue;

        flushActive();
        if (cmd == "define") {
          handleDefine(lineToks, displayFile, dirLine);
        } else if (cmd == "undef") {
          if (lineToks.size() >= 2 && lineToks[1].kind == TokKind::Ident) {
            macros_.erase(lineToks[1].text);
          }
        } else if (cmd == "include") {
          handleInclude(lineToks, realPath, displayFile, dirLine, depth, out);
        } else if (cmd == "pragma") {
          if (lineToks.size() >= 2 && lineToks[1].text == "once") {
            pragmaOnce_.insert(canon);
          } else if (lineToks.size() >= 5 &&
                     (lineToks[1].text == "push_macro" || lineToks[1].text == "pop_macro") &&
                     lineToks[2].text == "(" && lineToks[3].kind == TokKind::String &&
                     lineToks[4].text == ")") {
            std::string mname = unquoteString(lineToks[3].text);
            if (lineToks[1].text == "push_macro") {
              auto it = macros_.find(mname);
              if (it != macros_.end()) macroStack_[mname].push_back(it->second);
              else macroStack_[mname].push_back(std::nullopt);
            } else {
              auto sit = macroStack_.find(mname);
              if (sit != macroStack_.end() && !sit->second.empty()) {
                auto saved = std::move(sit->second.back());
                sit->second.pop_back();
                if (saved.has_value()) macros_[mname] = std::move(*saved);
                else macros_.erase(mname);
              }
            }
          }
        } else if (cmd == "error") {
          std::string msg;
          for (size_t k = 1; k < lineToks.size(); ++k) {
            if (k > 1 && lineToks[k].leadingSpace) msg.push_back(' ');
            msg += lineToks[k].text;
          }
          throw std::runtime_error(displayFile + ":" + std::to_string(dirLine) + ": #error " + msg);
        } else if (cmd == "warning" || cmd == "line") {
          // Ignore #warning; support #line number ["file"] optionally
          if (cmd == "line" && lineToks.size() >= 2) {
            auto exp = expandSequence(std::vector<Tok>(lineToks.begin() + 1, lineToks.end()), false);
            if (!exp.empty() && exp[0].kind == TokKind::Number) {
              int newLine = std::atoi(exp[0].text.c_str());
              std::string newFile = (exp.size() >= 2 && exp[1].kind == TokKind::String)
                                        ? unquoteString(exp[1].text)
                                        : displayFile;
              int delta = newLine - (i < n ? toks[i].line : dirLine + 1);
              for (size_t k = i; k < n; ++k) {
                toks[k].line += delta;
                toks[k].file = newFile;
              }
            }
          }
        }
        continue;
      }

      if (isActive()) {
        activeChunk.push_back(toks[i]);
      }
      ++i;
    }
    flushActive();
    if (!conds.empty()) {
      throw std::runtime_error(displayFile + ": unterminated #if/#ifdef directive");
    }
  }

  bool isMacroDefined(const std::string& name) const {
    if (name == "__FILE__" || name == "__LINE__" || name == "__DATE__" || name == "__TIME__" ||
        name == "__COUNTER__") {
      return true;
    }
    return macros_.count(name) > 0;
  }

  static std::string unquoteString(const std::string& s) {
    size_t a = s.find('"');
    size_t b = s.rfind('"');
    if (a != std::string::npos && b != std::string::npos && b > a) return s.substr(a + 1, b - a - 1);
    return s;
  }

  static std::string escapeString(const std::string& s) {
    std::string r = "\"";
    for (char c : s) {
      if (c == '\\' || c == '"') r.push_back('\\');
      r.push_back(c);
    }
    r.push_back('"');
    return r;
  }

  void handleDefine(const std::vector<Tok>& lineToks, const std::string& file, int line) {
    if (lineToks.size() < 2 || lineToks[1].kind != TokKind::Ident) {
      throw std::runtime_error(file + ":" + std::to_string(line) + ": expected macro name after #define");
    }
    Macro m;
    m.name = lineToks[1].text;
    size_t idx = 2;
    // Function-like macro iff '(' immediately follows macro name with NO leading whitespace
    if (idx < lineToks.size() && lineToks[idx].kind == TokKind::Punct && lineToks[idx].text == "(" &&
        !lineToks[idx].leadingSpace) {
      m.isFunc = true;
      ++idx;
      while (idx < lineToks.size() && !(lineToks[idx].kind == TokKind::Punct && lineToks[idx].text == ")")) {
        if (lineToks[idx].kind == TokKind::Punct && lineToks[idx].text == "...") {
          m.isVariadic = true;
          m.vaName = "__VA_ARGS__";
          ++idx;
          break;
        }
        if (lineToks[idx].kind != TokKind::Ident) {
          throw std::runtime_error(file + ":" + std::to_string(line) + ": invalid macro parameter");
        }
        std::string pname = lineToks[idx++].text;
        // GNU named variadic: args...
        if (idx < lineToks.size() && lineToks[idx].kind == TokKind::Punct && lineToks[idx].text == "...") {
          m.isVariadic = true;
          m.vaName = pname;
          ++idx;
          break;
        }
        m.params.push_back(pname);
        if (idx < lineToks.size() && lineToks[idx].kind == TokKind::Punct && lineToks[idx].text == ",") {
          ++idx;
        }
      }
      if (idx >= lineToks.size() || lineToks[idx].text != ")") {
        throw std::runtime_error(file + ":" + std::to_string(line) + ": missing ')' in #define");
      }
      ++idx;
    }
    for (size_t k = idx; k < lineToks.size(); ++k) {
      Tok bt = lineToks[k];
      if (k == idx) bt.leadingSpace = false;
      m.body.push_back(std::move(bt));
    }
    macros_[m.name] = std::move(m);
  }

  void handleInclude(const std::vector<Tok>& lineToks, const std::string& curRealPath,
                     const std::string& displayFile, int line, int depth, std::vector<Tok>& out) {
    if (lineToks.size() < 2) {
      throw std::runtime_error(displayFile + ":" + std::to_string(line) + ": empty #include");
    }
    auto parseHeaderFrom = [&](const std::vector<Tok>& ts, std::string& hdr, bool& angled) -> bool {
      if (ts.empty()) return false;
      if (ts[0].kind == TokKind::String) {
        angled = false;
        hdr = unquoteString(ts[0].text);
        return true;
      }
      if (ts[0].kind == TokKind::Punct && ts[0].text == "<") {
        angled = true;
        hdr.clear();
        for (size_t k = 1; k < ts.size(); ++k) {
          if (ts[k].kind == TokKind::Punct && ts[k].text == ">") return true;
          if (k > 1 && ts[k].leadingSpace) hdr.push_back(' ');
          hdr += ts[k].text;
        }
      }
      return false;
    };

    std::vector<Tok> rest(lineToks.begin() + 1, lineToks.end());
    std::string hdr;
    bool angled = false;
    if (!parseHeaderFrom(rest, hdr, angled)) {
      auto exp = expandSequence(rest, false);
      if (!parseHeaderFrom(exp, hdr, angled)) {
        throw std::runtime_error(displayFile + ":" + std::to_string(line) + ": malformed #include");
      }
    }
    std::string resolved = resolveInclude(hdr, angled, curRealPath);
    processFileImpl(resolved, resolved, depth + 1, out);
  }

  static std::string stringifyArg(const std::vector<Tok>& arg) {
    std::string raw;
    bool first = true;
    for (const auto& t : arg) {
      if (t.kind == TokKind::Newline) {
        if (!first && (raw.empty() || raw.back() != ' ')) raw.push_back(' ');
        continue;
      }
      if (!first && t.leadingSpace && (raw.empty() || raw.back() != ' ')) raw.push_back(' ');
      first = false;
      if (t.kind == TokKind::String || t.kind == TokKind::Char) {
        for (char c : t.text) {
          if (c == '\\' || c == '"') raw.push_back('\\');
          raw.push_back(c);
        }
      } else {
        raw += t.text;
      }
    }
    while (!raw.empty() && raw.back() == ' ') raw.pop_back();
    return "\"" + raw + "\"";
  }

  // Expand a token list using Dave Prosser's hide-set algorithm
  std::vector<Tok> expandSequence(const std::vector<Tok>& input, bool inIfExpr) {
    // Use a reversed stack so popping/pushing at the front is O(1)
    std::vector<Tok> stack(input.rbegin(), input.rend());
    std::vector<Tok> out;
    out.reserve(input.size());

    auto peekSkipNL = [&]() -> int {
      for (int idx = static_cast<int>(stack.size()) - 1; idx >= 0; --idx) {
        if (stack[idx].kind != TokKind::Newline) return idx;
      }
      return -1;
    };

    while (!stack.empty()) {
      Tok t = std::move(stack.back());
      stack.pop_back();

      if (inIfExpr && t.kind == TokKind::Ident && t.text == "defined") {
        int nextIdx = peekSkipNL();
        std::string mname;
        if (nextIdx >= 0 && stack[nextIdx].kind == TokKind::Punct && stack[nextIdx].text == "(") {
          while (!stack.empty() && stack.back().kind == TokKind::Newline) stack.pop_back();
          stack.pop_back();  // '('
          while (!stack.empty() && stack.back().kind == TokKind::Newline) stack.pop_back();
          if (!stack.empty() && stack.back().kind == TokKind::Ident) {
            mname = stack.back().text;
            stack.pop_back();
          }
          while (!stack.empty() && stack.back().kind == TokKind::Newline) stack.pop_back();
          if (!stack.empty() && stack.back().text == ")") stack.pop_back();
        } else if (nextIdx >= 0 && stack[nextIdx].kind == TokKind::Ident) {
          while (!stack.empty() && stack.back().kind == TokKind::Newline) stack.pop_back();
          mname = stack.back().text;
          stack.pop_back();
        }
        out.push_back({TokKind::Number, isMacroDefined(mname) ? "1" : "0", t.file, t.line, t.leadingSpace,
                       t.atBol, {}});
        continue;
      }

      if (t.kind != TokKind::Ident || t.hideset.count(t.text)) {
        out.push_back(std::move(t));
        continue;
      }

      // Dynamic builtin macros
      if (t.text == "__FILE__") {
        out.push_back({TokKind::String, escapeString(t.file), t.file, t.line, t.leadingSpace, t.atBol, {}});
        continue;
      }
      if (t.text == "__LINE__") {
        out.push_back({TokKind::Number, std::to_string(t.line), t.file, t.line, t.leadingSpace, t.atBol, {}});
        continue;
      }
      if (t.text == "__DATE__") {
        out.push_back({TokKind::String, "\"Jan  2 2027\"", t.file, t.line, t.leadingSpace, t.atBol, {}});
        continue;
      }
      if (t.text == "__TIME__") {
        out.push_back({TokKind::String, "\"00:00:00\"", t.file, t.line, t.leadingSpace, t.atBol, {}});
        continue;
      }
      if (t.text == "__COUNTER__") {
        out.push_back(
            {TokKind::Number, std::to_string(counter_++), t.file, t.line, t.leadingSpace, t.atBol, {}});
        continue;
      }

      auto mit = macros_.find(t.text);
      if (mit == macros_.end()) {
        out.push_back(std::move(t));
        continue;
      }
      const Macro& m = mit->second;

      if (!m.isFunc) {
        std::vector<Tok> repl = substituteObject(m, t);
        for (auto it = repl.rbegin(); it != repl.rend(); ++it) stack.push_back(std::move(*it));
        continue;
      }

      // Function-like macro: check if next non-newline token is '('
      int lpIdx = peekSkipNL();
      if (lpIdx < 0 || stack[lpIdx].kind != TokKind::Punct || stack[lpIdx].text != "(") {
        out.push_back(std::move(t));
        continue;
      }

      // Consume up to and including '('
      while (static_cast<int>(stack.size()) - 1 > lpIdx) stack.pop_back();
      stack.pop_back();  // '('

      // Collect balanced arguments
      std::vector<std::vector<Tok>> rawArgs;
      std::vector<Tok> curArg;
      int parenDepth = 0;
      Tok rparenTok = t;
      bool foundClose = false;
      while (!stack.empty()) {
        Tok a = std::move(stack.back());
        stack.pop_back();
        if (a.kind == TokKind::Newline) {
          if (!curArg.empty()) curArg.back().leadingSpace = curArg.back().leadingSpace;
          // Treat newline inside macro args as whitespace on the next token
          if (!stack.empty()) stack.back().leadingSpace = true;
          continue;
        }
        if (a.kind == TokKind::Punct && a.text == "(") {
          ++parenDepth;
          curArg.push_back(std::move(a));
        } else if (a.kind == TokKind::Punct && a.text == ")") {
          if (parenDepth == 0) {
            rparenTok = a;
            foundClose = true;
            break;
          }
          --parenDepth;
          curArg.push_back(std::move(a));
        } else if (a.kind == TokKind::Punct && a.text == "," && parenDepth == 0) {
          rawArgs.push_back(std::move(curArg));
          curArg.clear();
        } else {
          curArg.push_back(std::move(a));
        }
      }
      if (!foundClose) {
        throw std::runtime_error(t.file + ":" + std::to_string(t.line) + ": unterminated macro call '" +
                                 m.name + "'");
      }
      if (!curArg.empty() || !rawArgs.empty() || !m.params.empty() || m.isVariadic) {
        if (!(m.params.empty() && !m.isVariadic && rawArgs.empty() && curArg.empty())) {
          rawArgs.push_back(std::move(curArg));
        }
      }

      std::vector<Tok> repl = substituteFunc(m, t, rparenTok, rawArgs, inIfExpr);
      for (auto it = repl.rbegin(); it != repl.rend(); ++it) stack.push_back(std::move(*it));
    }

    return out;
  }

  std::vector<Tok> applyTokenPaste(const std::vector<Tok>& seq, const Tok& callSite) {
    std::vector<Tok> res;
    size_t i = 0;
    while (i < seq.size()) {
      if (i + 2 < seq.size() && seq[i + 1].kind == TokKind::Punct && seq[i + 1].text == "##") {
        std::string combined = seq[i].text + seq[i + 2].text;
        bool sp = seq[i].leadingSpace;
        bool bol = seq[i].atBol;
        size_t j = i + 3;
        while (j + 1 < seq.size() && seq[j].kind == TokKind::Punct && seq[j].text == "##") {
          combined += seq[j + 1].text;
          j += 2;
        }
        if (!combined.empty()) {
          auto pasted = lexSource(combined, callSite.file, callSite.line);
          bool first = true;
          for (auto& pt : pasted) {
            if (pt.kind == TokKind::Newline) continue;
            if (first) {
              pt.leadingSpace = sp;
              pt.atBol = bol;
              first = false;
            }
            res.push_back(std::move(pt));
          }
        }
        i = j;
      } else {
        if (!(seq[i].kind == TokKind::Punct && seq[i].text == "##")) {
          res.push_back(seq[i]);
        }
        ++i;
      }
    }
    return res;
  }

  std::vector<Tok> substituteObject(const Macro& m, const Tok& callSite) {
    std::vector<Tok> pre;
    pre.reserve(m.body.size());
    for (const auto& bt : m.body) {
      Tok c = bt;
      c.file = callSite.file;
      c.line = callSite.line;
      pre.push_back(std::move(c));
    }
    std::vector<Tok> res = applyTokenPaste(pre, callSite);
    for (size_t k = 0; k < res.size(); ++k) {
      res[k].hideset = callSite.hideset;
      res[k].hideset.insert(m.name);
      if (k == 0) {
        res[k].leadingSpace = callSite.leadingSpace;
        res[k].atBol = callSite.atBol;
      }
    }
    return res;
  }

  std::vector<Tok> substituteFunc(const Macro& m, const Tok& callSite, const Tok& rparenTok,
                                  const std::vector<std::vector<Tok>>& rawArgs, bool inIfExpr) {
    std::unordered_map<std::string, std::vector<Tok>> rawMap;
    for (size_t i = 0; i < m.params.size(); ++i) {
      if (i < rawArgs.size()) rawMap[m.params[i]] = rawArgs[i];
      else rawMap[m.params[i]] = {};
    }
    bool vaEmpty = true;
    if (m.isVariadic) {
      std::vector<Tok> va;
      if (rawArgs.size() > m.params.size()) {
        for (size_t i = m.params.size(); i < rawArgs.size(); ++i) {
          if (i > m.params.size()) {
            va.push_back({TokKind::Punct, ",", callSite.file, callSite.line, false, false, {}});
          }
          for (size_t k = 0; k < rawArgs[i].size(); ++k) {
            Tok ct = rawArgs[i][k];
            if (k == 0 && i > m.params.size()) ct.leadingSpace = true;
            va.push_back(std::move(ct));
          }
        }
      }
      vaEmpty = va.empty();
      rawMap[m.vaName] = std::move(va);
    }

    std::unordered_map<std::string, std::vector<Tok>> expMap;
    auto getExpanded = [&](const std::string& pname) -> const std::vector<Tok>& {
      auto it = expMap.find(pname);
      if (it != expMap.end()) return it->second;
      expMap[pname] = expandSequence(rawMap[pname], inIfExpr);
      return expMap[pname];
    };

    // Pass 1: handle '#' stringification, GNU ', ## __VA_ARGS__', raw args around '##', and expanded args elsewhere
    std::vector<Tok> stage;
    const auto& body = m.body;
    for (size_t i = 0; i < body.size(); ++i) {
      // '#' stringification
      if (body[i].kind == TokKind::Punct && body[i].text == "#" && i + 1 < body.size() &&
          body[i + 1].kind == TokKind::Ident && rawMap.count(body[i + 1].text)) {
        std::string s = stringifyArg(rawMap[body[i + 1].text]);
        stage.push_back({TokKind::String, s, callSite.file, callSite.line, body[i].leadingSpace, false, {}});
        ++i;
        continue;
      }
      // GNU extension: `, ## __VA_ARGS__` drops the comma when variadic args are empty
      if (m.isVariadic && body[i].kind == TokKind::Punct && body[i].text == "," && i + 2 < body.size() &&
          body[i + 1].kind == TokKind::Punct && body[i + 1].text == "##" &&
          body[i + 2].kind == TokKind::Ident && body[i + 2].text == m.vaName) {
        if (!vaEmpty) {
          Tok comma = body[i];
          comma.file = callSite.file;
          comma.line = callSite.line;
          stage.push_back(std::move(comma));
          const auto& vaExp = getExpanded(m.vaName);
          for (size_t k = 0; k < vaExp.size(); ++k) {
            Tok ct = vaExp[k];
            if (k == 0) ct.leadingSpace = true;
            stage.push_back(std::move(ct));
          }
        }
        i += 2;
        continue;
      }

      bool leftOfPaste = (i + 1 < body.size() && body[i + 1].kind == TokKind::Punct && body[i + 1].text == "##");
      bool rightOfPaste = (i > 0 && body[i - 1].kind == TokKind::Punct && body[i - 1].text == "##");

      if (body[i].kind == TokKind::Ident && rawMap.count(body[i].text)) {
        if (leftOfPaste || rightOfPaste) {
          const auto& rvec = rawMap[body[i].text];
          if (rvec.empty()) {
            // Empty placeholder token so `a ## EMPTY` yields `a`
            stage.push_back({TokKind::Ident, "", callSite.file, callSite.line, body[i].leadingSpace, false, {}});
          } else {
            for (size_t k = 0; k < rvec.size(); ++k) {
              Tok ct = rvec[k];
              if (k == 0) ct.leadingSpace = body[i].leadingSpace;
              stage.push_back(std::move(ct));
            }
          }
        } else {
          const auto& evec = getExpanded(body[i].text);
          for (size_t k = 0; k < evec.size(); ++k) {
            Tok ct = evec[k];
            if (k == 0) ct.leadingSpace = body[i].leadingSpace;
            stage.push_back(std::move(ct));
          }
        }
        continue;
      }

      Tok c = body[i];
      c.file = callSite.file;
      c.line = callSite.line;
      stage.push_back(std::move(c));
    }

    // Pass 2: execute `##` token pasting and strip empty placeholder tokens
    std::vector<Tok> pasted = applyTokenPaste(stage, callSite);
    std::vector<Tok> res;
    res.reserve(pasted.size());
    std::unordered_set<std::string> baseHide;
    for (const auto& h : callSite.hideset) {
      if (rparenTok.hideset.count(h)) baseHide.insert(h);
    }
    baseHide.insert(m.name);

    for (auto& pt : pasted) {
      if (pt.text.empty()) continue;
      for (const auto& h : baseHide) pt.hideset.insert(h);
      res.push_back(std::move(pt));
    }
    if (!res.empty()) {
      res[0].leadingSpace = callSite.leadingSpace;
      res[0].atBol = callSite.atBol;
    }
    return res;
  }

  // =========================================================================
  // #if / #elif Integer Constant Expression Evaluator (C99 §6.10.1)
  // =========================================================================
  struct ExprParser {
    const std::vector<Tok>& ts;
    size_t pos = 0;
    std::string file;
    int line = 1;

    const Tok* peek() const { return pos < ts.size() ? &ts[pos] : nullptr; }
    bool eat(const char* p) {
      if (pos < ts.size() && ts[pos].kind == TokKind::Punct && ts[pos].text == p) {
        ++pos;
        return true;
      }
      return false;
    }

    Val parseCond() {
      Val c = parseLor();
      if (eat("?")) {
        Val t = parseCond();
        if (!eat(":")) throw std::runtime_error(file + ":" + std::to_string(line) + ": expected ':' in #if");
        Val f = parseCond();
        bool uns = t.isUnsigned || f.isUnsigned;
        return {c.u != 0 ? t.u : f.u, uns};
      }
      return c;
    }

    Val parseLor() {
      Val l = parseLand();
      while (eat("||")) {
        Val r = parseLand();
        l = {(l.u != 0 || r.u != 0) ? 1ULL : 0ULL, false};
      }
      return l;
    }

    Val parseLand() {
      Val l = parseBor();
      while (eat("&&")) {
        Val r = parseBor();
        l = {(l.u != 0 && r.u != 0) ? 1ULL : 0ULL, false};
      }
      return l;
    }

    Val parseBor() {
      Val l = parseBxor();
      while (eat("|")) {
        Val r = parseBxor();
        l = {l.u | r.u, l.isUnsigned || r.isUnsigned};
      }
      return l;
    }

    Val parseBxor() {
      Val l = parseBand();
      while (eat("^")) {
        Val r = parseBand();
        l = {l.u ^ r.u, l.isUnsigned || r.isUnsigned};
      }
      return l;
    }

    Val parseBand() {
      Val l = parseEq();
      while (eat("&")) {
        Val r = parseEq();
        l = {l.u & r.u, l.isUnsigned || r.isUnsigned};
      }
      return l;
    }

    Val parseEq() {
      Val l = parseRel();
      while (true) {
        if (eat("==")) {
          Val r = parseRel();
          l = {l.u == r.u ? 1ULL : 0ULL, false};
        } else if (eat("!=")) {
          Val r = parseRel();
          l = {l.u != r.u ? 1ULL : 0ULL, false};
        } else {
          break;
        }
      }
      return l;
    }

    Val parseRel() {
      Val l = parseShift();
      while (true) {
        if (eat("<")) {
          Val r = parseShift();
          bool u = l.isUnsigned || r.isUnsigned;
          bool res = u ? (l.u < r.u) : (static_cast<int64_t>(l.u) < static_cast<int64_t>(r.u));
          l = {res ? 1ULL : 0ULL, false};
        } else if (eat("<=")) {
          Val r = parseShift();
          bool u = l.isUnsigned || r.isUnsigned;
          bool res = u ? (l.u <= r.u) : (static_cast<int64_t>(l.u) <= static_cast<int64_t>(r.u));
          l = {res ? 1ULL : 0ULL, false};
        } else if (eat(">")) {
          Val r = parseShift();
          bool u = l.isUnsigned || r.isUnsigned;
          bool res = u ? (l.u > r.u) : (static_cast<int64_t>(l.u) > static_cast<int64_t>(r.u));
          l = {res ? 1ULL : 0ULL, false};
        } else if (eat(">=")) {
          Val r = parseShift();
          bool u = l.isUnsigned || r.isUnsigned;
          bool res = u ? (l.u >= r.u) : (static_cast<int64_t>(l.u) >= static_cast<int64_t>(r.u));
          l = {res ? 1ULL : 0ULL, false};
        } else {
          break;
        }
      }
      return l;
    }

    Val parseShift() {
      Val l = parseAdd();
      while (true) {
        if (eat("<<")) {
          Val r = parseAdd();
          l = {l.u << (r.u & 63), l.isUnsigned};
        } else if (eat(">>")) {
          Val r = parseAdd();
          uint64_t v = l.isUnsigned ? (l.u >> (r.u & 63))
                                    : static_cast<uint64_t>(static_cast<int64_t>(l.u) >> (r.u & 63));
          l = {v, l.isUnsigned};
        } else {
          break;
        }
      }
      return l;
    }

    Val parseAdd() {
      Val l = parseMul();
      while (true) {
        if (eat("+")) {
          Val r = parseMul();
          l = {l.u + r.u, l.isUnsigned || r.isUnsigned};
        } else if (eat("-")) {
          Val r = parseMul();
          l = {l.u - r.u, l.isUnsigned || r.isUnsigned};
        } else {
          break;
        }
      }
      return l;
    }

    Val parseMul() {
      Val l = parseUnary();
      while (true) {
        if (eat("*")) {
          Val r = parseUnary();
          l = {l.u * r.u, l.isUnsigned || r.isUnsigned};
        } else if (eat("/")) {
          Val r = parseUnary();
          bool u = l.isUnsigned || r.isUnsigned;
          if (r.u == 0) {
            l = {0, u};
          } else if (u) {
            l = {l.u / r.u, true};
          } else {
            int64_t a = static_cast<int64_t>(l.u), b = static_cast<int64_t>(r.u);
            l = {static_cast<uint64_t>((a == INT64_MIN && b == -1) ? INT64_MIN : (a / b)), false};
          }
        } else if (eat("%")) {
          Val r = parseUnary();
          bool u = l.isUnsigned || r.isUnsigned;
          if (r.u == 0) {
            l = {0, u};
          } else if (u) {
            l = {l.u % r.u, true};
          } else {
            int64_t a = static_cast<int64_t>(l.u), b = static_cast<int64_t>(r.u);
            l = {static_cast<uint64_t>((a == INT64_MIN && b == -1) ? 0 : (a % b)), false};
          }
        } else {
          break;
        }
      }
      return l;
    }

    Val parseUnary() {
      if (eat("+")) return parseUnary();
      if (eat("-")) {
        Val v = parseUnary();
        return {static_cast<uint64_t>(-static_cast<int64_t>(v.u)), v.isUnsigned};
      }
      if (eat("~")) {
        Val v = parseUnary();
        return {~v.u, v.isUnsigned};
      }
      if (eat("!")) {
        Val v = parseUnary();
        return {v.u == 0 ? 1ULL : 0ULL, false};
      }
      return parsePrimary();
    }

    static Val parseNumber(const std::string& s) {
      bool uns = false;
      for (char c : s) {
        if (c == 'u' || c == 'U') uns = true;
      }
      uint64_t v = 0;
      if (s.size() > 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B')) {
        for (size_t i = 2; i < s.size() && (s[i] == '0' || s[i] == '1'); ++i) {
          v = (v << 1) | static_cast<uint64_t>(s[i] - '0');
        }
      } else {
        v = std::strtoull(s.c_str(), nullptr, 0);
      }
      return {v, uns};
    }

    static Val parseChar(const std::string& s) {
      size_t q = s.find('\'');
      if (q == std::string::npos || q + 1 >= s.size()) return {0, false};
      size_t i = q + 1;
      if (s[i] != '\\') return {static_cast<uint64_t>(static_cast<unsigned char>(s[i])), false};
      ++i;
      if (i >= s.size()) return {0, false};
      switch (s[i]) {
        case 'n': return {'\n', false};
        case 't': return {'\t', false};
        case 'r': return {'\r', false};
        case '0':
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '7': {
          uint64_t v = 0;
          for (int k = 0; k < 3 && i < s.size() && s[i] >= '0' && s[i] <= '7'; ++k, ++i) {
            v = v * 8 + static_cast<uint64_t>(s[i] - '0');
          }
          return {v, false};
        }
        case 'x': {
          ++i;
          uint64_t v = 0;
          while (i < s.size() && std::isxdigit(static_cast<unsigned char>(s[i]))) {
            char h = s[i++];
            v = v * 16 + (std::isdigit(static_cast<unsigned char>(h)) ? (h - '0') : (std::tolower(h) - 'a' + 10));
          }
          return {v, false};
        }
        case 'a': return {'\a', false};
        case 'b': return {'\b', false};
        case 'f': return {'\f', false};
        case 'v': return {'\v', false};
        default: return {static_cast<uint64_t>(static_cast<unsigned char>(s[i])), false};
      }
    }

    Val parsePrimary() {
      if (eat("(")) {
        Val v = parseCond();
        eat(")");
        return v;
      }
      const Tok* t = peek();
      if (!t) return {0, false};
      ++pos;
      if (t->kind == TokKind::Number) return parseNumber(t->text);
      if (t->kind == TokKind::Char) return parseChar(t->text);
      if (t->kind == TokKind::Ident) return {t->text == "true" ? 1ULL : 0ULL, false};
      return {0, false};
    }
  };

  bool evalIfExpr(const std::vector<Tok>& rawExpr, const std::string& file, int line) {
    // Support __has_include(...) / __has_builtin(...) gracefully in #if expressions
    std::vector<Tok> pre;
    for (size_t i = 0; i < rawExpr.size(); ++i) {
      if (rawExpr[i].kind == TokKind::Ident &&
          (rawExpr[i].text == "__has_builtin" || rawExpr[i].text == "__has_attribute")) {
        size_t j = i + 1;
        if (j < rawExpr.size() && rawExpr[j].text == "(") {
          ++j;
          std::string arg = (j < rawExpr.size()) ? rawExpr[j].text : "";
          while (j < rawExpr.size() && rawExpr[j].text != ")") ++j;
          bool ok = false;
          if (rawExpr[i].text == "__has_attribute") {
            ok = (arg == "aligned" || arg == "packed" || arg == "__aligned__" || arg == "__packed__");
          } else {
            ok = (arg.rfind("__builtin_", 0) == 0);
          }
          pre.push_back({TokKind::Number, ok ? "1" : "0", file, line, rawExpr[i].leadingSpace, false, {}});
          i = j;
          continue;
        }
      }
      pre.push_back(rawExpr[i]);
    }

    auto expanded = expandSequence(pre, /*inIfExpr=*/true);
    std::vector<Tok> clean;
    for (auto& t : expanded) {
      if (t.kind != TokKind::Newline) clean.push_back(std::move(t));
    }
    if (clean.empty()) return false;
    ExprParser parser{clean, 0, file, line};
    return parser.parseCond().u != 0;
  }

  // Safely serialize pp-tokens back to C source without accidental token merging
  static bool needsSeparator(const Tok& prev, const Tok& cur) {
    if (prev.kind == TokKind::Newline || cur.kind == TokKind::Newline) return false;
    if (cur.leadingSpace) return true;
    auto isWord = [](TokKind k) { return k == TokKind::Ident || k == TokKind::Number; };
    if (isWord(prev.kind) && isWord(cur.kind)) return true;
    if (prev.kind == TokKind::Number && (cur.text == "." || cur.text == "+" || cur.text == "-")) return true;
    if (prev.text == "." && cur.kind == TokKind::Number) return true;
    if (prev.kind == TokKind::Ident && prev.text == "L" &&
        (cur.kind == TokKind::String || cur.kind == TokKind::Char)) {
      return true;
    }
    // Avoid accidental digraph/multi-char punctuator fusion: + +, - -, - >, < <, > >, = =, & &, | |, / *, / /
    if (prev.kind == TokKind::Punct && cur.kind == TokKind::Punct && !prev.text.empty() && !cur.text.empty()) {
      char a = prev.text.back();
      char b = cur.text.front();
      if (a == b && (a == '+' || a == '-' || a == '<' || a == '>' || a == '=' || a == '&' || a == '|' ||
                     a == '#' || a == '/' || a == '.')) {
        return true;
      }
      if (b == '=' && (a == '<' || a == '>' || a == '!' || a == '=' || a == '+' || a == '-' || a == '*' ||
                       a == '/' || a == '%' || a == '&' || a == '^' || a == '|')) {
        return true;
      }
      if (a == '-' && b == '>') return true;
      if (a == '/' && (b == '*' || b == '/')) return true;
    }
    return false;
  }

  static std::string renderTokens(const std::vector<Tok>& toks) {
    std::string out;
    out.reserve(toks.size() * 4);
    const Tok* prev = nullptr;
    for (const auto& t : toks) {
      if (t.kind == TokKind::Newline) {
        if (!out.empty() && out.back() != '\n') out.push_back('\n');
        prev = &t;
        continue;
      }
      if (prev && needsSeparator(*prev, t)) out.push_back(' ');
      out += t.text;
      prev = &t;
    }
    if (!out.empty() && out.back() != '\n') out.push_back('\n');
    return out;
  }
};

}  // namespace cc98::frontend
