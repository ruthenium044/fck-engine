#ifndef FCK_DYNARR_H_INCLUDED
#define FCK_DYNARR_H_INCLUDED

#ifndef FCK_KLL_H_INCLUDED
#error kll.h not included before dynarr
#endif // !FCK_KLL_H_INCLUDED

#ifndef FCK_KLL_MALLOC_H_INCLUDED
#error kll_malloc.h not included before dynarr
#endif // !FCK_KLL_MALLOC_H_INCLUDED

#include <fckc_inttypes.h>

struct kll_allocator;

// TODO: Align, add data for padding before, not after!
// TODO: The names are shit. I do not like capacity, count and element_size anymore...
typedef struct fck_dynarr_info
{
	struct kll_allocator *allocator;
	fckc_size_t           element_size;
	fckc_u32              capacity;
	fckc_u32              count;
} fck_dynarr_info;

// Ok, this is all a bit bs,
// We should do a [-1] on the ptr to get the count... YES! YES! That is it.
static inline void            *fck_dynarr_alloc(struct kll_allocator *allocator, fckc_size_t element_size, fckc_size_t capacity);
static inline fck_dynarr_info *fck_dynarr_get_info(const void *ptr);
static inline void             fck_dynarr_free(void *ptr);
static inline fckc_size_t      fck_dynarr_count(const void *ptr);
static inline void             fck_dynarr_expand(void **ref_ptr, fckc_size_t element_size);

#define fck_dynarr_new(type, allocator, size) (type *)fck_dynarr_alloc((struct kll_allocator *)(allocator), (sizeof(type)), (size))
#define fck_dynarr_destroy(ptr)               fck_dynarr_free(ptr)

#define fck_dynarr_add(ptr, value) fck_dynarr_expand((void **)&(ptr), sizeof(value)), (ptr)[fck_dynarr_count(ptr) - 1] = value
#define fck_dynarr_clear(ptr)      fck_dynarr_get_info(ptr)->count = 0

#include <fck_dynarr.inl>

#endif // !FCK_DYNARR_H_INCLUDED
