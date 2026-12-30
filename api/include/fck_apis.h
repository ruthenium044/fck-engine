#ifndef FCK_APIS_H_INCLUDED
#define FCK_APIS_H_INCLUDED

#define symbol(lhs, ...) lhs##__VA_ARGS__

#define function(X, Y, Z) X + Y + Z
#define usage             function(6, 7, 8)

#if 4 symbol(=, =) 5
#endif

#define X
#define Y     5
#define PLUS  +
#define EQ    ==
#define EXTRA X + Y

#define FUCK      5##4##7
#define EXTRAFUCK PL##US

#if FUCK EXTRAFUCK Y PLUS Z EQ 5
#endif

const int test = EXTRA;
#undef Y
#define Y 6
#if X PLUS Y PLUS Z EQ 6
#endif

#include <fckc_inttypes.h>

#define fck_api_registry_name "fck-api-registry"

typedef struct fck_api_registry
{
	int         (*add)(const char *name, void *api);
	fckc_size_t (*implementations)(const char *name, void ***apis);
	void       *(*find)(const char *name);
	int         (*remove)(const char *name, void *api);
	const char *(*nameof)(void *api);
} fck_api_registry;

// Both arguments are allowed to be NULL!
typedef void *(fck_load_func)(fck_api_registry * registry, void *old_implementation);

#endif // !FCK_APIS_H_INCLUDED