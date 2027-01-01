#ifndef _CC98_ASSERT_H
#define _CC98_ASSERT_H

void abort(void);
#ifdef NDEBUG
#define assert(expr) ((void)0)
#else
#define assert(expr) ((expr) ? (void)0 : abort())
#endif
#define static_assert _Static_assert

#endif
