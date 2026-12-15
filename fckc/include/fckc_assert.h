#include <fckc_inttypes.h>

#include <assert.h>

#define fck_assert assert

#define fck_static_assert(expr, diagnostic)                                                                                                \
	extern int (*fck_static_assert_hidden_function(void))[!!sizeof(struct { int error : (expr) ? 2 : -1; })]

#define fck_fail fck_assert(0)