#include "cc98.h"
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct DriverCfg DriverCfg;
struct DriverCfg {
  const char *target;
  const char *builtin_inc;
  PtrVec inc_dirs;
  PtrVec defines;
  PtrVec undefs;
  int opt_level;
  bool emit_ir;
  bool emit_cfg;
  bool emit_json;
  bool preprocess;
  bool nostdinc;
  bool print_after_all;
  bool pass_stats;
  bool dump_regalloc;
  bool use_native_obj;
  bool strict_native_obj;
};

static void print_usage(const char *prog) {
  printf("Usage: %s [options] <input files...>\n"
         "Options:\n"
         "  -E                       Preprocess only (built-in C99 preprocessor)\n"
         "  -S                       Compile only; emit assembly (.s)\n"
         "  -c                       Compile and assemble to ELF64 object (.o)\n"
         "  -o <file>                Write output to <file>\n"
         "  -O0 | -O1 | -O2 | -O3    Optimization level (default: -O0)\n"
         "  -I <dir>                 Add directory to include search path\n"
         "  -D <name>[=<val>]        Define preprocessor macro\n"
         "  -U <name>                Undefine preprocessor macro\n"
         "  --target=x86_64|rv64     Target architecture (default: x86_64)\n"
         "  --preprocess             Run built-in C99 preprocessor before parsing\n"
         "  --nostdinc, -nostdinc    Do not search built-in standard include directory\n"
         "  --native-obj | --gas     Use built-in ELF64 .o writer (default) or GNU as\n"
         "  --emit-ir                Emit textual SSA IR\n"
         "  --emit-cfg               Emit Graphviz .dot control flow graph\n"
         "  --emit-json              Emit full pipeline trace as JSON\n"
         "  --print-after-all        Dump IR to stderr after each optimization pass\n"
         "  --pass-stats             Print per-pass instruction count stats to stderr\n"
         "  --dump-regalloc          Print live intervals & register allocation to stderr\n"
         "  -h, --help               Show this help message\n",
         prog);
}

static bool is_dir_exists(const char *p) {
  struct stat st;
  return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static const char *detect_builtin_include(const char *argv0) {
  char buf[4096];
  long n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  const char *exe = argv0;
  if (n > 0) {
    buf[n] = '\0';
    exe = buf;
  }
  const char *slash = strrchr(exe, '/');
  if (slash) {
    char *dir = arena_strndup(exe, (size_t)(slash - exe));
    /* Check `<exe_dir>/include` first, then `<exe_dir>/../include` (for `build/cc98-stage2`) */
    char *c1 = arena_fmt("%s/include", dir);
    if (is_dir_exists(c1)) return c1;
    char *c2 = arena_fmt("%s/../include", dir);
    if (is_dir_exists(c2)) return c2;
  }
  return "include";
}

static const char *basename_of(const char *path) {
  const char *s = strrchr(path, '/');
  return s ? s + 1 : path;
}

static char *replace_ext(const char *filename, const char *new_ext) {
  const char *base = basename_of(filename);
  const char *dot = strrchr(base, '.');
  if (!dot) return arena_fmt("%s%s", base, new_ext);
  char *stem = arena_strndup(base, (size_t)(dot - base));
  return arena_fmt("%s%s", stem, new_ext);
}

static int run_subproc(char *const argv[]) {
  pid_t pid = fork();
  if (pid < 0) return 1;
  if (pid == 0) {
    execvp(argv[0], argv);
    fprintf(stderr, "cc98: failed to exec '%s'\n", argv[0]);
    _Exit(127);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) return 1;
  return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

static bool write_text_file(const char *path, const char *data, size_t len) {
  if (!path || strcmp(path, "-") == 0) {
    return fwrite(data, 1, len, stdout) == len;
  }
  FILE *fp = fopen(path, "wb");
  if (!fp) {
    fprintf(stderr, "cc98: cannot open '%s' for writing\n", path);
    return false;
  }
  size_t w = fwrite(data, 1, len, fp);
  fclose(fp);
  return w == len;
}

static int compile_c_unit(const char *input_path, const DriverCfg *cfg, StrBuf *out_buf) {
  types_init();

  Token *toks = NULL;
  if (cfg->preprocess) {
    CppOpts copts;
    memset(&copts, 0, sizeof(copts));
    copts.include_dirs = cfg->inc_dirs;
    copts.system_include_dirs.items = NULL;
    pvec_push(&copts.system_include_dirs, (void *)cfg->builtin_inc);
    copts.defines = cfg->defines;
    copts.undefs = cfg->undefs;
    copts.target = cfg->target;
    copts.nostdinc = cfg->nostdinc;
    toks = preprocess_file(input_path, &copts);
  } else {
    char *raw = read_entire_file(input_path, NULL);
    if (!raw) {
      fprintf(stderr, "cc98: cannot open '%s'\n", input_path);
      return 1;
    }
    toks = lex_string(raw, input_path, 1);
  }

  toks = finalize_literal_tokens(toks);
  AstObj *tu = parse_translation_unit(toks);
  bool is_rv64 = (strcmp(cfg->target, "rv64") == 0);
  IrModule *mod = irgen_module(tu, is_rv64);

  if (!ir_verify_module(mod)) {
    fprintf(stderr, "IR verification failed after IRGen\n");
    return 1;
  }

  PtrVec pass_recs;
  memset(&pass_recs, 0, sizeof(pass_recs));
  if (cfg->emit_json) {
    PassRec *r0 = (PassRec *)arena_alloc(sizeof(PassRec));
    r0->name = "irgen";
    r0->before_insts = ir_count_module_insts(mod);
    r0->after_insts = r0->before_insts;
    r0->changed = true;
    StrBuf sb;
    sb_init(&sb);
    ir_print_module(mod, &sb);
    r0->ir_snap = arena_strndup(sb.data, sb.len);
    sb_free(&sb);
    pvec_push(&pass_recs, r0);
  }

  if (!run_opt_pipeline(mod, cfg->opt_level, cfg->print_after_all, cfg->pass_stats, cfg->emit_json,
                        &pass_recs)) {
    return 1;
  }

  if (cfg->emit_ir) {
    ir_print_module(mod, out_buf);
    return 0;
  }
  if (cfg->emit_cfg) {
    ir_export_cfg(mod, out_buf);
    return 0;
  }

  if (cfg->emit_json) {
    /* Snapshot SSA CFG before PhiElim */
    StrBuf cfg_json;
    sb_init(&cfg_json);
    sb_puts(&cfg_json, "[\n");
    bool first_fn = true;
    for (IrFunc *fn = mod->funcs_head; fn; fn = fn->next) {
      if (fn->is_decl) continue;
      if (!first_fn) sb_puts(&cfg_json, ",\n");
      first_fn = false;
      sb_puts(&cfg_json, "    {\"name\": \"");
      json_escape_append(&cfg_json, fn->name);
      sb_puts(&cfg_json, "\", \"blocks\": [\n");
      for (IrBlock *bb = fn->blocks_head; bb; bb = bb->next) {
        sb_puts(&cfg_json, "      {\"name\": \"");
        json_escape_append(&cfg_json, bb->name);
        sb_puts(&cfg_json, "\", \"insts\": [");
        bool first_in = true;
        for (IrInst *in = bb->head; in; in = in->next) {
          if (!first_in) sb_puts(&cfg_json, ", ");
          first_in = false;
          StrBuf ib;
          sb_init(&ib);
          ir_print_inst(in, &ib);
          sb_putc(&cfg_json, '"');
          json_escape_append(&cfg_json, ib.data);
          sb_putc(&cfg_json, '"');
          sb_free(&ib);
        }
        sb_puts(&cfg_json, "], \"edges\": [");
        if (bb->tail) {
          if (bb->tail->op == IR_BR && bb->tail->target_true) {
            sb_printf(&cfg_json, "{\"target\": \"%s\", \"label\": \"\"}", bb->tail->target_true->name);
          } else if (bb->tail->op == IR_CONDBR) {
            bool em = false;
            if (bb->tail->target_true) {
              sb_printf(&cfg_json, "{\"target\": \"%s\", \"label\": \"T\"}",
                        bb->tail->target_true->name);
              em = true;
            }
            if (bb->tail->target_false) {
              if (em) sb_puts(&cfg_json, ", ");
              sb_printf(&cfg_json, "{\"target\": \"%s\", \"label\": \"F\"}",
                        bb->tail->target_false->name);
            }
          }
        }
        sb_printf(&cfg_json, "]}%s\n", bb->next ? "," : "");
      }
      sb_puts(&cfg_json, "    ]}");
    }
    sb_puts(&cfg_json, "\n  ]");

    run_post_ssa_passes(mod, cfg->opt_level);
    StrBuf asm_buf;
    sb_init(&asm_buf);
    PtrVec ra_json;
    memset(&ra_json, 0, sizeof(ra_json));
    if (is_rv64) emit_rv64_module(mod, &asm_buf, cfg->dump_regalloc, &ra_json);
    else emit_x86_64_module(mod, &asm_buf, cfg->dump_regalloc, &ra_json);

    sb_printf(out_buf, "{\n  \"target\": \"%s\",\n  \"optLevel\": %d,\n  \"passes\": [\n",
              cfg->target, cfg->opt_level);
    for (int i = 0; i < pass_recs.len; ++i) {
      const PassRec *p = (const PassRec *)pass_recs.items[i];
      sb_printf(out_buf,
                "    {\"name\": \"%s\", \"instsBefore\": %zu, \"instsAfter\": %zu, \"changed\": %s, "
                "\"ir\": \"",
                p->name, p->before_insts, p->after_insts, p->changed ? "true" : "false");
      json_escape_append(out_buf, p->ir_snap);
      sb_printf(out_buf, "\"}%s\n", (i + 1 < pass_recs.len) ? "," : "");
    }
    sb_printf(out_buf, "  ],\n  \"cfg\": %s,\n  \"regalloc\": [\n", cfg_json.data);
    for (int i = 0; i < ra_json.len; ++i) {
      sb_printf(out_buf, "%s%s\n", (const char *)ra_json.items[i], (i + 1 < ra_json.len) ? "," : "");
    }
    sb_puts(out_buf, "  ],\n  \"asm\": \"");
    json_escape_append(out_buf, asm_buf.data);
    sb_puts(out_buf, "\"\n}\n");

    sb_free(&cfg_json);
    sb_free(&asm_buf);
    return 0;
  }

  run_post_ssa_passes(mod, cfg->opt_level);
  if (is_rv64) emit_rv64_module(mod, out_buf, cfg->dump_regalloc, NULL);
  else emit_x86_64_module(mod, out_buf, cfg->dump_regalloc, NULL);
  return 0;
}

static bool has_ext(const char *path, const char *ext) {
  const char *dot = strrchr(basename_of(path), '.');
  return dot && strcmp(dot, ext) == 0;
}

static int assemble_asm_to_obj(const char *asm_text, size_t asm_len, const char *obj_path,
                               const DriverCfg *cfg, int idx) {
  if (cfg->use_native_obj && strcmp(cfg->target, "x86_64") == 0) {
    if (assemble_x86_64_elf64(asm_text, obj_path)) return 0;
    if (cfg->strict_native_obj) {
      fprintf(stderr, "cc98: native ELF64 x86_64 assembler encountered unsupported syntax\n");
      return 1;
    }
  }
  char *tmp_s = arena_fmt("/tmp/cc98_c_asm_%d_%d.s", getpid(), idx);
  if (!write_text_file(tmp_s, asm_text, asm_len)) return 1;
  int rc = 1;
  if (strcmp(cfg->target, "x86_64") == 0) {
    char *av[] = {"as", "--64", tmp_s, "-o", (char *)obj_path, NULL};
    rc = run_subproc(av);
  } else {
    char *av[] = {"riscv64-linux-gnu-gcc", "-c", tmp_s, "-o", (char *)obj_path, NULL};
    rc = run_subproc(av);
  }
  unlink(tmp_s);
  return rc;
}

int main(int argc, char **argv) {
  const char *prog_base = basename_of(argv[0]);
  bool is_driver = (strncmp(prog_base, "cc98", 4) == 0);

  DriverCfg cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.target = "x86_64";
  cfg.builtin_inc = detect_builtin_include(argv[0]);
  cfg.use_native_obj = true;

  const char *out_path = NULL;
  const char *forced_lang = NULL;
  bool mode_e = false, mode_s = false, mode_c = false;
  bool emit_dep = false;
  const char *dep_file = NULL, *dep_target = NULL;
  bool link_shared = false, link_pie_explicit = false;

  PtrVec input_files;
  PtrVec link_items; /* char* (either file path or "-l..." / "-Wl,...") */
  IntVec link_is_file;
  PtrVec extra_link_flags;
  memset(&input_files, 0, sizeof(input_files));
  memset(&link_items, 0, sizeof(link_items));
  memset(&link_is_file, 0, sizeof(link_is_file));
  memset(&extra_link_flags, 0, sizeof(extra_link_flags));

  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i];
    if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
      print_usage(argv[0]);
      return 0;
    }
    if (strcmp(a, "--version") == 0) {
      printf("cc98 (self-hosted pure C99 optimizing compiler, x86_64 & rv64)\n");
      return 0;
    }
    if (strcmp(a, "-v") == 0 && argc == 2) {
      fprintf(stderr, "cc98 version 2.0-c99 (self-hosting)\n");
      return 0;
    }
    if (strcmp(a, "-E") == 0) mode_e = true;
    else if (strcmp(a, "-S") == 0) mode_s = true;
    else if (strcmp(a, "-c") == 0) mode_c = true;
    else if (strcmp(a, "-o") == 0 && i + 1 < argc) out_path = argv[++i];
    else if (strncmp(a, "-o", 2) == 0 && a[2] != '\0') out_path = a + 2;
    else if (strcmp(a, "-O0") == 0) cfg.opt_level = 0;
    else if (strcmp(a, "-O") == 0 || strcmp(a, "-O1") == 0 || strcmp(a, "-Og") == 0) cfg.opt_level = 1;
    else if (strcmp(a, "-O2") == 0 || strcmp(a, "-Os") == 0) cfg.opt_level = 2;
    else if (strcmp(a, "-O3") == 0 || strcmp(a, "-Ofast") == 0) cfg.opt_level = 3;
    else if (strncmp(a, "-O", 2) == 0 && a[2] >= '0' && a[2] <= '9') {
      int lv = atoi(a + 2);
      cfg.opt_level = lv > 3 ? 3 : (lv < 0 ? 0 : lv);
    } else if ((strcmp(a, "-I") == 0 || strcmp(a, "-isystem") == 0 || strcmp(a, "-iquote") == 0) &&
               i + 1 < argc) {
      pvec_push(&cfg.inc_dirs, argv[++i]);
    } else if (strncmp(a, "-I", 2) == 0 && a[2] != '\0') {
      pvec_push(&cfg.inc_dirs, (void *)(a + 2));
    } else if (strcmp(a, "-D") == 0 && i + 1 < argc) {
      pvec_push(&cfg.defines, argv[++i]);
    } else if (strncmp(a, "-D", 2) == 0 && a[2] != '\0') {
      pvec_push(&cfg.defines, (void *)(a + 2));
    } else if (strcmp(a, "-U") == 0 && i + 1 < argc) {
      pvec_push(&cfg.undefs, argv[++i]);
    } else if (strncmp(a, "-U", 2) == 0 && a[2] != '\0') {
      pvec_push(&cfg.undefs, (void *)(a + 2));
    } else if (strcmp(a, "--target") == 0 && i + 1 < argc) {
      cfg.target = argv[++i];
    } else if (strncmp(a, "--target=", 9) == 0) {
      cfg.target = a + 9;
    } else if (strcmp(a, "--preprocess") == 0 || strcmp(a, "--builtin-cpp") == 0) {
      cfg.preprocess = true;
    } else if (strcmp(a, "--nostdinc") == 0 || strcmp(a, "-nostdinc") == 0) {
      cfg.nostdinc = true;
    } else if (strcmp(a, "--native-obj") == 0) {
      cfg.use_native_obj = true;
      cfg.strict_native_obj = true;
    } else if (strcmp(a, "--gas") == 0) {
      cfg.use_native_obj = false;
    } else if (strcmp(a, "--emit-ir") == 0) cfg.emit_ir = true;
    else if (strcmp(a, "--emit-cfg") == 0) cfg.emit_cfg = true;
    else if (strcmp(a, "--emit-json") == 0) cfg.emit_json = true;
    else if (strcmp(a, "--print-after-all") == 0) cfg.print_after_all = true;
    else if (strcmp(a, "--pass-stats") == 0) cfg.pass_stats = true;
    else if (strcmp(a, "--dump-regalloc") == 0) cfg.dump_regalloc = true;
    else if (strcmp(a, "-x") == 0 && i + 1 < argc) forced_lang = argv[++i];
    else if (strcmp(a, "-MD") == 0 || strcmp(a, "-MMD") == 0) emit_dep = true;
    else if (strcmp(a, "-MP") == 0) { /* accepted */ }
    else if (strcmp(a, "-MF") == 0 && i + 1 < argc) dep_file = argv[++i];
    else if ((strcmp(a, "-MT") == 0 || strcmp(a, "-MQ") == 0) && i + 1 < argc) dep_target = argv[++i];
    else if (strcmp(a, "-l") == 0 && i + 1 < argc) {
      pvec_push(&link_items, arena_fmt("-l%s", argv[++i]));
      ivec_push(&link_is_file, 0);
    } else if (strncmp(a, "-l", 2) == 0 && a[2] != '\0') {
      pvec_push(&link_items, (void *)a);
      ivec_push(&link_is_file, 0);
    } else if (strcmp(a, "-L") == 0 && i + 1 < argc) {
      pvec_push(&extra_link_flags, arena_fmt("-L%s", argv[++i]));
    } else if (strncmp(a, "-L", 2) == 0 && a[2] != '\0') {
      pvec_push(&extra_link_flags, (void *)a);
    } else if (strncmp(a, "-Wl,", 4) == 0) {
      pvec_push(&link_items, (void *)a);
      ivec_push(&link_is_file, 0);
    } else if (strcmp(a, "-pthread") == 0 || strcmp(a, "-rdynamic") == 0 ||
               strcmp(a, "-static") == 0 || strcmp(a, "-s") == 0 || strcmp(a, "-fPIC") == 0 ||
               strcmp(a, "-fpic") == 0) {
      pvec_push(&extra_link_flags, (void *)a);
    } else if (strcmp(a, "-shared") == 0) {
      link_shared = true;
      pvec_push(&extra_link_flags, (void *)a);
    } else if (strcmp(a, "-pie") == 0 || strcmp(a, "-no-pie") == 0) {
      link_pie_explicit = true;
      pvec_push(&extra_link_flags, (void *)a);
    } else if (a[0] == '-' && (strncmp(a, "-g", 2) == 0 || strcmp(a, "-w") == 0 ||
                               strncmp(a, "-pedantic", 9) == 0 || strcmp(a, "-ansi") == 0 ||
                               strcmp(a, "-pipe") == 0 || strcmp(a, "-v") == 0 ||
                               strncmp(a, "-std=", 5) == 0 || strncmp(a, "-W", 2) == 0 ||
                               strncmp(a, "-f", 2) == 0 || strncmp(a, "-m", 2) == 0)) {
      /* Standard GCC flags accepted cleanly */
    } else if (a[0] == '-' && strcmp(a, "-") != 0) {
      fprintf(stderr, "cc98: unrecognized option '%s'\n", a);
      return 1;
    } else {
      pvec_push(&input_files, (void *)a);
      pvec_push(&link_items, (void *)a);
      ivec_push(&link_is_file, 1);
    }
  }

  if (input_files.len == 0) {
    fprintf(stderr, "cc98: error: no input file\n");
    return 1;
  }
  if (strcmp(cfg.target, "x86_64") != 0 && strcmp(cfg.target, "rv64") != 0) {
    fprintf(stderr, "cc98: error: unsupported target '%s'\n", cfg.target);
    return 1;
  }

  /* 1. Preprocess-only (-E) */
  if (mode_e) {
    StrBuf out;
    sb_init(&out);
    for (int i = 0; i < input_files.len; ++i) {
      CppOpts copts;
      memset(&copts, 0, sizeof(copts));
      copts.include_dirs = cfg.inc_dirs;
      pvec_push(&copts.system_include_dirs, (void *)cfg.builtin_inc);
      copts.defines = cfg.defines;
      copts.undefs = cfg.undefs;
      copts.target = cfg.target;
      copts.nostdinc = cfg.nostdinc;
      Token *toks = preprocess_file((const char *)input_files.items[i], &copts);
      render_tokens(toks, &out);
    }
    bool ok = write_text_file(out_path, out.data, out.len);
    sb_free(&out);
    return ok ? 0 : 1;
  }

  /* 2. Assembly / IR / CFG / JSON output */
  bool special = cfg.emit_ir || cfg.emit_cfg || cfg.emit_json;
  if (special || mode_s || (!is_driver && !mode_c && input_files.len == 1)) {
    if (is_driver || mode_s) cfg.preprocess = true;
    for (int i = 0; i < input_files.len; ++i) {
      const char *in_f = (const char *)input_files.items[i];
      const char *cur_out = out_path;
      if (!cur_out && mode_s) cur_out = replace_ext(in_f, ".s");
      StrBuf out;
      sb_init(&out);
      int rc = compile_c_unit(in_f, &cfg, &out);
      if (rc != 0) {
        sb_free(&out);
        return rc;
      }
      bool ok = write_text_file(cur_out, out.data, out.len);
      sb_free(&out);
      if (!ok) return 1;
    }
    return 0;
  }

  /* 3. Compile & Assemble (-c -> .o) */
  if (mode_c) {
    cfg.preprocess = true;
    if (out_path && input_files.len > 1) {
      fprintf(stderr, "cc98: cannot specify -o with -c and multiple files\n");
      return 1;
    }
    for (int i = 0; i < input_files.len; ++i) {
      const char *in_f = (const char *)input_files.items[i];
      const char *obj_out = out_path ? out_path : replace_ext(in_f, ".o");
      bool is_c = (forced_lang && strcmp(forced_lang, "c") == 0) || has_ext(in_f, ".c") ||
                  has_ext(in_f, ".cmm") || has_ext(in_f, ".i");
      if (is_c) {
        StrBuf asm_buf;
        sb_init(&asm_buf);
        int rc = compile_c_unit(in_f, &cfg, &asm_buf);
        if (rc != 0) {
          sb_free(&asm_buf);
          return rc;
        }
        rc = assemble_asm_to_obj(asm_buf.data, asm_buf.len, obj_out, &cfg, i);
        sb_free(&asm_buf);
        if (rc != 0) return rc;
      } else if (has_ext(in_f, ".s") || has_ext(in_f, ".S")) {
        size_t slen = 0;
        char *stext = read_entire_file(in_f, &slen);
        if (!stext) return 1;
        if (assemble_asm_to_obj(stext, slen, obj_out, &cfg, i) != 0) return 1;
      } else {
        fprintf(stderr, "cc98: unsupported input for -c: '%s'\n", in_f);
        return 1;
      }

      if (emit_dep || dep_file) {
        const char *df = dep_file ? dep_file : replace_ext(obj_out, ".d");
        const char *dt = dep_target ? dep_target : obj_out;
        char *dtxt = arena_fmt("%s: %s\n", dt, in_f);
        write_text_file(df, dtxt, strlen(dtxt));
      }
    }
    return 0;
  }

  /* 4. Full Compile + Assemble + Link Mode */
  cfg.preprocess = true;
  const char *final_out = out_path ? out_path : "a.out";
  const char *ld_drv = (strcmp(cfg.target, "rv64") == 0) ? "riscv64-linux-gnu-gcc" : "gcc";

  PtrVec argv_ld;
  PtrVec temp_objs;
  memset(&argv_ld, 0, sizeof(argv_ld));
  memset(&temp_objs, 0, sizeof(temp_objs));

  pvec_push(&argv_ld, (void *)ld_drv);
  if (!link_shared && !link_pie_explicit) pvec_push(&argv_ld, "-no-pie");
  for (int i = 0; i < extra_link_flags.len; ++i) pvec_push(&argv_ld, extra_link_flags.items[i]);

  int unit_idx = 0;
  for (int i = 0; i < link_items.len; ++i) {
    const char *it = (const char *)link_items.items[i];
    if (!link_is_file.items[i]) {
      pvec_push(&argv_ld, (void *)it);
      continue;
    }
    bool is_c = (forced_lang && strcmp(forced_lang, "c") == 0) || has_ext(it, ".c") ||
                has_ext(it, ".cmm") || has_ext(it, ".i");
    if (is_c) {
      StrBuf asm_buf;
      sb_init(&asm_buf);
      int rc = compile_c_unit(it, &cfg, &asm_buf);
      if (rc != 0) {
        sb_free(&asm_buf);
        for (int k = 0; k < temp_objs.len; ++k) unlink((const char *)temp_objs.items[k]);
        return rc;
      }
      char *tmp_o = arena_fmt("/tmp/cc98_c_obj_%d_%d.o", getpid(), unit_idx);
      rc = assemble_asm_to_obj(asm_buf.data, asm_buf.len, tmp_o, &cfg, unit_idx++);
      sb_free(&asm_buf);
      if (rc != 0) {
        for (int k = 0; k < temp_objs.len; ++k) unlink((const char *)temp_objs.items[k]);
        return rc;
      }
      pvec_push(&temp_objs, tmp_o);
      pvec_push(&argv_ld, tmp_o);
    } else {
      pvec_push(&argv_ld, (void *)it);
    }
  }
  pvec_push(&argv_ld, "-o");
  pvec_push(&argv_ld, (void *)final_out);
  pvec_push(&argv_ld, NULL);

  int lrc = run_subproc((char *const *)argv_ld.items);
  for (int k = 0; k < temp_objs.len; ++k) unlink((const char *)temp_objs.items[k]);
  return lrc;
}
