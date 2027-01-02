#ifndef _CC98_STDARG_H
#define _CC98_STDARG_H

#ifdef __riscv
typedef void *va_list;
typedef va_list __builtin_va_list;
typedef va_list __gnuc_va_list;
#define va_start(ap, last) __builtin_va_start(&(ap))
#define va_end(ap) ((void)0)
#define va_arg(ap, type) (*(type *)__cc98_va_arg(&(ap), sizeof(type), 0))
#define va_copy(dst, src) ((dst) = (src))
#else
/* System V AMD64 va_list layout */
typedef struct {
  unsigned int gp_offset;
  unsigned int fp_offset;
  void *overflow_arg_area;
  void *reg_save_area;
} __va_list_tag;
typedef __va_list_tag va_list[1];
typedef __va_list_tag __builtin_va_list[1];
typedef __va_list_tag __gnuc_va_list[1];

#define va_start(ap, last) __builtin_va_start(ap)
#define va_end(ap) ((void)0)
#define va_arg(ap, type) (*(type *)__cc98_va_arg(ap, sizeof(type), __cc98_is_float((type)0)))
#define va_copy(dst, src) ((dst)[0] = (src)[0])
#endif

#endif
