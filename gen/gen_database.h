#ifndef GEN_DATABASE_H_INLUCDED
#define GEN_DATABASE_H_INLUCDED

struct kll_allocator;
struct kll_arena;
struct gen_entry;

typedef struct gen_database
{
	// The goal should be taht we do not have to HUG allocator since the transactions between lifetime and temp are clean
	struct kll_allocator *allocator;
	struct kll_arena     *lifetime;
	struct kll_arena     *temp;

	/* set */ struct gen_entry *entries;
} gen_database;


#endif // !GEN_DATABASE_H_INLUCDED