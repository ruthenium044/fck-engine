#ifndef GEN_TOKENISER_H_INCLUDED
#define GEN_TOKENISER_H_INCLUDED

#include <fckc_inttypes.h>

typedef struct source_text
{
	fckc_size_t len;

	union {
		const char *indirect;
		char        direct[sizeof(void *)];
	} as;
} source_text;

// TODO: Remove the invalid from the sub types!

typedef enum token_category
{
	// Yup... These names are long. Dang it

	token_category_invalid = 0LLU,
	token_category_common, // Common is essentially a set of flag, also remove the identifier type! :) mauybe rename common to identifier
	token_category_constant,
	token_category_preprocessor,
	token_category_punctuator_single,
	token_category_punctuator_multi,
	token_category_keyword_standard,
	token_category_keyword_extended,
} token_category;

typedef enum token_any_type
{
	token_any_count   = 32,
	token_any_invalid = token_any_count,
} token_any_type;

#define token_to_any(value) ((token_any_type)(value))

// SHOULD BE CALLED FLAG!!
typedef enum token_common_type
{
	// Having category common only with identifier is a bit stupid tbh
	// The author of this is a stupid, stupid man
	token_common_identifier,

	token_common_count,
	token_common_invalid = token_common_count,

	token_common_has_post_space = 1 << token_common_count,
} token_common_type;

typedef enum token_keyword_standard_type
{
	token_keyword_standard_auto,
	token_keyword_standard_break,
	token_keyword_standard_case,
	token_keyword_standard_char,
	token_keyword_standard_const,
	token_keyword_standard_continue,
	token_keyword_standard_default,
	token_keyword_standard_do,
	token_keyword_standard_double,
	token_keyword_standard_else,
	token_keyword_standard_enum,
	token_keyword_standard_extern,
	token_keyword_standard_float,
	token_keyword_standard_for,
	token_keyword_standard_goto,
	token_keyword_standard_if,
	token_keyword_standard_int,
	token_keyword_standard_long,
	token_keyword_standard_register,
	token_keyword_standard_return,
	token_keyword_standard_short,
	token_keyword_standard_signed,
	token_keyword_standard_sizeof,
	token_keyword_standard_static,
	token_keyword_standard_struct,
	token_keyword_standard_switch,
	token_keyword_standard_typedef,
	token_keyword_standard_union,
	token_keyword_standard_unsigned,
	token_keyword_standard_void,
	token_keyword_standard_volatile,
	token_keyword_standard_while,

	token_keyword_standard_count,
	token_keyword_standard_invalid = token_keyword_standard_count,
} token_keyword_standard_type;

typedef enum token_keyword_extended_type
{
	token_keyword_extended_inline,
	token_keyword_extended_restrict,
	token_keyword_extended_Alignas,
	token_keyword_extended_Alignof,
	token_keyword_extended_Atomic,
	token_keyword_extended_Bool,
	token_keyword_extended_Complex,
	token_keyword_extended_Generic,
	token_keyword_extended_Imaginary,
	token_keyword_extended_Noreturn,
	token_keyword_extended_Thread_local,
	token_keyword_extended_Static_assert,

	token_keyword_extended_count,
	token_keyword_extended_invalid = token_keyword_extended_count,
} token_keyword_extended_type;

typedef enum token_constant_type
{
	token_constant_string,
	token_constant_char,
	token_constant_integer,
	token_constant_decimal,

	token_constant_count,
	token_constant_invalid = token_constant_count,
} token_constant_type;

typedef enum token_preprocessor_type
{
	token_preprocessor_define,
	token_preprocessor_elif,
	token_preprocessor_else,
	token_preprocessor_endif,
	token_preprocessor_error,
	token_preprocessor_if,
	token_preprocessor_ifdef,
	token_preprocessor_ifndef,
	token_preprocessor_include,
	token_preprocessor_line,
	token_preprocessor_pragma,
	token_preprocessor_undef,

	token_preprocessor_elifdef,
	token_preprocessor_elifndef,

	token_preprocessor_defined,
	token_preprocessor_header_name,
	token_preprocessor_va_args,
	token_preprocessor_embed,

	token_preprocessor_count,
	token_preprocessor_invalid = token_preprocessor_count,

} token_preprocessor_type;

typedef enum token_punctuator_single_type
{
	// Hot section
	token_punctuator_single_lbracket,
	token_punctuator_single_rbracket,
	token_punctuator_single_lparen,
	token_punctuator_single_rparen,
	token_punctuator_single_lbrace,
	token_punctuator_single_rbrace,

	token_punctuator_single_question,
	token_punctuator_single_semicolon,
	token_punctuator_single_colon,
	token_punctuator_single_comma,
	token_punctuator_single_tilde,
	token_punctuator_single_newline,

	// Different kind of hot
	token_punctuator_single_dot,
	token_punctuator_single_plus,
	token_punctuator_single_minus,
	token_punctuator_single_percent,
	token_punctuator_single_star,
	token_punctuator_single_slash,
	token_punctuator_single_caret,
	token_punctuator_single_ampersand,
	token_punctuator_single_pipe,
	token_punctuator_single_exclaim,
	token_punctuator_single_less,
	token_punctuator_single_greater,
	token_punctuator_single_equal,
	// TODO: Maybe move to pp
	token_punctuator_single_hash,

	token_punctuator_single_count,
	token_punctuator_single_invalid = token_punctuator_single_count,
} token_punctuator_single_type;

typedef enum token_punctuator_multi_type
{
	token_punctuator_multi_arrow,
	token_punctuator_multi_minus_minus,
	token_punctuator_multi_plus_plus,

	token_punctuator_multi_less_less,
	token_punctuator_multi_greater_greater,

	token_punctuator_multi_less_equal,
	token_punctuator_multi_greater_equal,
	token_punctuator_multi_equal_equal,
	token_punctuator_multi_exclaim_equal,
	token_punctuator_multi_ampersand_ampersand,
	token_punctuator_multi_pipe_pipe,

	token_punctuator_multi_ellipsis,
	token_punctuator_multi_plus_equal,
	token_punctuator_multi_minus_equal,
	token_punctuator_multi_star_equal,
	token_punctuator_multi_slash_equal,
	token_punctuator_multi_percent_equal,
	token_punctuator_multi_less_less_equal,
	token_punctuator_multi_greater_greater_equal,
	token_punctuator_multi_ampersand_equal,
	token_punctuator_multi_pipe_equal,
	token_punctuator_multi_caret_equal,

	// TODO: Maybe move to pp
	token_punctuator_multi_hash_hash,

	// token_punctuator_multi_digraph_lbracket,
	// token_punctuator_multi_digraph_rbracket,
	// token_punctuator_multi_digraph_lbrace,
	// token_punctuator_multi_digraph_rbrace,
	// token_punctuator_multi_digraph_hash,
	// token_punctuator_multi_digraph_hash_hash,

	token_punctuator_multi_count,
	token_punctuator_multi_invalid = token_punctuator_multi_count,
} token_punctuator_multi_type;

// TODO: Two struct of arrays
// - source_text[count]
// - tokens[count]
// - For that to happen I need to split the punctuators into single and multi
// - But I also need to split keywords into basic and extended

// This name backhands - I think we want to have .raw to see full 8 bits, but also category and type...

enum
{
	token_category_bitcnt  = 3,
	token_type_bitcnt      = 5,
	token_category_bitmask = (1 << token_category_bitcnt) - 1,
	token_type_bitmask     = (1 << token_type_bitcnt) - 1,
};

typedef struct token
{
	fck_alias(token_category, fckc_u8) category : token_category_bitcnt;
	fck_alias(token_any_type, fckc_u8) type : token_type_bitcnt;
} token;

#define token_of(tok, c) ((tok).category == (c))

#define token_is(tok, c, t)     (token_of(tok, c) && (tok).type == (t))
#define token_is_not(tok, c, t) !(token_is(tok, c, t))

#define make_token(cat, t)                                                                                                                 \
	(token)                                                                                                                                \
	{                                                                                                                                      \
		.category = (cat), .type = (t)                                                                                                     \
	}

struct kll_allocator;
struct kll_arena;

struct token_soa;

struct token_soa *token_soa_new(struct kll_allocator *allocator, fckc_size_t capacity);
void              token_soa_delete(struct kll_allocator *allocator, struct token_soa *soa);
fckc_size_t       token_soa_count(const struct token_soa *soa);
fckc_size_t       token_soa_split_const(const struct token_soa *soa, const source_text **text, const token **tokens);
fckc_size_t       token_soa_split(struct token_soa *soa, source_text **text, token **tokens);
void              token_soa_add(struct kll_allocator *allocator, struct token_soa **psoa, const source_text *text, const token *tok);

void token_soa_add_range(struct kll_allocator *a, struct token_soa **psoa, const source_text *s, const token *t, fckc_size_t c);

typedef struct gen_entry
{
	fckc_u64          hash;
	const char       *name;
	const char       *path;
	struct token_soa *soa;
} gen_entry;

struct gen_database;

struct gen_database *gen_database_new(struct kll_allocator *allocator);
void                 gen_database_delete(struct gen_database *database);
const gen_entry     *gen_tokenise_from_file(struct gen_database *database, const char *name, const char *path);
const gen_entry     *gen_database_get(struct gen_database *database, const char *name, fckc_size_t len);
const gen_entry     *gen_database_get_from_cstring(struct gen_database *database, const char *name);

struct token_soa *gen_tokensise(struct kll_allocator *persistent, struct kll_arena *temp, char *source, fckc_size_t len);

struct token_soa *gen_tokenise_encapsulate(struct kll_arena *arena, source_text lhs, source_text centre, source_text rhs);
struct token_soa *gen_tokenise_glue(struct kll_arena *arena, source_text lhs, source_text rhs);

int         source_text_equals(const source_text *lhs, const source_text *rhs);
source_text source_text_from_string_length(const char *text, fckc_size_t len);

// TODO: Absolutely fucking remove this one later - Or make it look nice ;)
void tokens_print(struct token_soa *soa);

#define source_text_from_literal(txt) source_text_from_string_length((txt), sizeof("" txt "") - 1)

inline static int source_text_empty(const source_text *text)
{
	return text->len ? 0 : 1;
}

static inline const char *source_text_get(const source_text *text)
{
	// The things we do to keep up a good if-statement
	if (text->len <= sizeof(text->as.direct))
	{
		return text->as.direct;
	}
	return text->as.indirect;
}

static inline int common_token_has(token tok, token_common_type common)
{
	if (token_of(tok, token_category_common))
	{
		return sht_test(tok.type, to_int(common));
	}
	return 0;
}

#endif // !GEN_TOKENISER_H_INCLUDED
