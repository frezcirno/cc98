#ifndef _CC98_ASSERT_H
#define _CC98_ASSERT_H

void abort(void);
#define assert(expr) ((expr) ? (void)0 : abort())

#endif
