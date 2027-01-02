
#include "gen_tokeniser.h"

#include <kll.h>
#include <kll_format.h>
#include <kll_malloc.h>

#include <fck_dynarr.h>
#include <fck_set.h>

#include <fckc_math.h>
#include <limits.h>

#include <fck_hash.h>

#include <stdio.h>
#include <string.h>

#include <fckc_bits.h>
#include <fckc_simd.h>

#include <fck_os.h>

/*	TODO:
 *	character-constant:
 *	’ c-char-sequence ’
 *	L’ c-char-sequence ’
 *	u’ c-char-sequence ’
 *	U’ c-char-sequence ’
 * encoding-prefix:
 *	u8
 *	u
 *	U
 *	L
 * */
// TODO: Alternative tokens
// We can inject and, and_eq, bitand, bitor, and so on as keywords
// Digraphs... well... fuck, but it is just five additions
// Trigraphs... FUCK
// Technically... %:%: is more than a trigraph. DOUBLE-FUCK

// TODO: Rename bunch of shit in here...

fck_static_assert(to_size_t(token_common_count) <= to_size_t(token_any_count), "Oh no.");
fck_static_assert(to_size_t(token_constant_count) <= to_size_t(token_any_count), "Ouch.");
fck_static_assert(to_size_t(token_preprocessor_count) <= to_size_t(token_any_count), "Ehhh...");
fck_static_assert(to_size_t(token_keyword_standard_count) <= to_size_t(token_any_count), "Yikes...");
fck_static_assert(to_size_t(token_keyword_extended_count) <= to_size_t(token_any_count), "Ouchie");
fck_static_assert(to_size_t(token_punctuator_single_count) <= to_size_t(token_any_count), "Whoops.");
fck_static_assert(to_size_t(token_punctuator_multi_count) <= to_size_t(token_any_count), "Bummer.");

typedef enum chartype
{
	// TECHNICALLY only alpha, digit and alnum need to be strict flags...

	// MAYBE treating none as space is the way to go.
	chartype_none           = 0,                               // I think asserting on NONE is ok (0–8 | 14–31 | (127))
	chartype_space          = 1 << 0,                          // 9-13 | 32
	chartype_digit          = 1 << 1,                          // 48–57
	chartype_alpha          = 1 << 2,                          // 65-90 | 97-122
	chartype_alnum          = chartype_digit | chartype_alpha, // 48–57 | 65-90 | 97-122
	chartype_punct          = 1 << 3,                          // 33-47 | 58-64 | 91-96 | 123–126
	// Let's see if this is a good idea....
	chartype_line_comment   = 1 << 4,
	chartype_block_comment  = 1 << 5,
	chartype_char_literal   = 1 << 6,
	chartype_string_literal = 1 << 7,
	chartype_any_literal    = chartype_char_literal | chartype_string_literal, // urgh...
} chartype;

typedef enum tokenise_state_type
{
	tokenise_state_none = 0,
	tokenise_state_pp_or_id_or_keyword,
	tokenise_state_number,
	tokenise_state_symbol,
	tokenise_state_line_comment,
	tokenise_state_block_comment,
	tokenise_state_string_literal,
	tokenise_state_char_literal,

} tokenise_state_type;

static int fck_isdigit(char c)
{
	switch (c)
	{
	case '0':
	case '1':
	case '2':
	case '3':
	case '4':
	case '5':
	case '6':
	case '7':
	case '8':
	case '9': return chartype_digit;
	}
	return chartype_none;
}

static int fck_isspace(char c)
{
	if (c == ' ')
	{
		return chartype_space;
	}
	if (c >= '\t' && c <= '\r')
	{
		return chartype_space;
	}
	return chartype_none;
}

// Renaming these function macro defines would be golden
#define source_text_state_transition_to(condition, state, target)                                                                          \
	case (condition): (state) = (target); break

#define source_text_state_any_to(state, target)                                                                                            \
	default: (state) = (target); break

#define conditional_switch for (int fckc_concat(i, __LINE__) = 1; fckc_concat(i, __LINE__) != 0; fckc_concat(i, __LINE__) = 0)

#define conditional_case(condition, state, target)                                                                                         \
	if ((condition))                                                                                                                       \
	{                                                                                                                                      \
		(state) = (target);                                                                                                                \
		break;                                                                                                                             \
	}

#define token_symbol_hash(c) (((c) ^ ((c) >> 3)) & 31)

#define token_hashed_symbol_case_break(num, holder, type)                                                                                  \
	case (token_symbol_hash(num)): (holder) = (type); break

#define token_hashed_symbol_case(num, holder, type)                                                                                        \
	case (token_symbol_hash(num)): (holder) = (type);

#define token_symbol_assign_if(condition, result, target)                                                                                  \
	if ((condition))                                                                                                                       \
	{                                                                                                                                      \
		(result) = (target);                                                                                                               \
		break;                                                                                                                             \
	}

typedef struct token_keyword_entry
{
	const char    *raw;
	fckc_size_t    len;
	token_category category;
	token_any_type type;
} token_keyword_entry;

static token_keyword_entry keyword_table[128];

static int tokeniser_up_and_running = 0;

typedef struct token_object
{
	source_text text;

	fck_alias(token_category, fckc_u8) category : 3;
	fck_alias(token_any_type, fckc_u8) type     : 5;

} token_object;

// hehe, soa vla
typedef struct token_soa
{
	fckc_size_t capacity;
	fckc_size_t count;

	struct
	{
		source_text *text;
		token       *token;
	} access;

	struct
	{
		// These should NEVER get accessed. PLEASE, PLEASE, PLEASE
		source_text text;
		token       token;
	} memory[1];
} token_soa;

token_soa *token_soa_new(struct kll_allocator *allocator, fckc_size_t capacity)
{
	fck_assert(capacity && "Please, don't pass in fucking 0 - Maybe later...");

	token_soa *soa;

	// I keep forgetting if this was portable. Well, we will find out
	const fckc_size_t total = offsetof(token_soa, memory[capacity]);

	soa           = (token_soa *)kll_malloc(allocator, total);
	soa->capacity = capacity;
	soa->count    = 0;

	soa->access.text = (source_text *)fckc_pointer_add(soa->memory, 0);

	const fckc_size_t token_alignment = alignof(token);
	const fckc_size_t token_offset    = fckc_align(sizeof(*soa->access.text) * capacity, token_alignment);

	soa->access.token = (token *)fckc_pointer_add(soa->access.text, token_offset);
	return soa;
}

void token_soa_delete(struct kll_allocator *allocator, token_soa *soa)
{
	kll_free(allocator, soa);
}

fckc_size_t token_soa_count(const token_soa *soa)
{
	return soa->count;
}

fckc_size_t token_soa_split_const(const token_soa *soa, const source_text **text, const token **tokens)
{
	if (text)
	{
		*text = soa->access.text;
	}
	if (tokens)
	{
		*tokens = soa->access.token;
	}
	return soa->count;
}

fckc_size_t token_soa_split(token_soa *soa, source_text **text, token **tokens)
{
	if (text)
	{
		*text = soa->access.text;
	}
	if (tokens)
	{
		*tokens = soa->access.token;
	}
	return soa->count;
}

static inline token_soa *token_soa_resize(struct kll_allocator *allocator, token_soa *soa, fckc_size_t extra)
{
	if (soa->count + extra >= soa->capacity)
	{
		source_text      *src_text;
		token            *src_tokens;
		const fckc_size_t count = token_soa_split(soa, &src_text, &src_tokens);

		const fckc_size_t capacity = (count + extra) * 2;
		token_soa        *other    = token_soa_new(allocator, capacity);

		source_text      *dst_text;
		token            *dst_tokens;
		const fckc_size_t zero = token_soa_split(other, &dst_text, &dst_tokens);
		fck_assert(zero == 0);

		other->count = count;
		memcpy(dst_text, src_text, sizeof(*src_text) * count);
		memcpy(dst_tokens, src_tokens, sizeof(*dst_tokens) * count);

		token_soa_delete(allocator, soa);
		return other;
	}
	return soa;
}

void token_soa_add(struct kll_allocator *allocator, token_soa **psoa, const source_text *text, const token *tok)
{
	fck_assert(psoa && *psoa && "I am not handling that");

	*psoa = token_soa_resize(allocator, *psoa, 0);

	token_soa *soa = *psoa;

	soa->access.text[soa->count]  = *text;
	soa->access.token[soa->count] = *tok;

	soa->count = soa->count + 1;
}

void token_soa_add_range(struct kll_allocator *a, struct token_soa **psoa, const source_text *s, const token *t, fckc_size_t c)
{
	fck_assert(psoa && *psoa && "I am not handling that");

	// I made it zero based cause I am dumb, so I do - 1 :)
	*psoa = token_soa_resize(a, *psoa, c - 1);

	token_soa *soa = *psoa;

	source_text      *text;
	token            *tokens;
	const fckc_size_t count = token_soa_split(soa, &text, &tokens);
	memcpy(text + count, s, c * sizeof(*s));
	memcpy(tokens + count, t, c * sizeof(*t));
	soa->count = soa->count + c;
}

static void token_soa_add_from_object(struct kll_allocator *allocator, token_soa **psoa, token_object tok)
{
	token compressed = {.category = tok.category, .type = tok.type};
	token_soa_add(allocator, psoa, &tok.text, &compressed);
}

int source_text_equals(const source_text *lhs, const source_text *rhs)
{
	if (lhs->len != rhs->len)
	{
		return 0;
	}
	return memcmp(source_text_get(lhs), source_text_get(rhs), lhs->len) == 0;
}

source_text source_text_from_string_length(const char *text, fckc_size_t len)
{
	source_text result = {0};

	result.len = len;
	if (len <= sizeof(result.as.direct))
	{
		memcpy(result.as.direct, text, len);
	}
	else
	{
		result.as.indirect = text;
	}
	return result;
}

static source_text source_text_from_string_string(const char *begin, const char *end)
{
	const fckc_size_t len = end - begin;
	return source_text_from_string_length(begin, len);
}

static token_object token_create_invalid(const source_text *text)
{
	const token_object result = {
		.category = token_category_invalid,
		.text     = *text,
	};
	return result;
}

static token_object token_create_common(const source_text *text, token_common_type type)
{
	// TODO: Make it nice and safe, the common token type allows traits on it!
	// fck_assert(type < token_common_count);

	const token_object result = {
		.category = token_category_common,
		.type     = type,
		.text     = *text,
	};
	return result;
}

static token_object token_create_any(const source_text *text, token_category category, token_any_type type)
{
	fck_assert(type < token_any_count);

	const token_object result = {
		.category = category,
		.type     = type,
		.text     = *text,
	};
	return result;
}

static token_object token_create_constant(const source_text *text, token_constant_type type)
{
	fck_assert(type < token_constant_count);

	const token_object result = {
		.category = token_category_constant,
		.type     = type,
		.text     = *text,
	};
	return result;
}

static token_object token_create_preprocessor(const source_text *text, token_preprocessor_type type)
{
	fck_assert(type < token_preprocessor_count);

	const token_object result = {
		.category = token_category_preprocessor,
		.type     = type,
		.text     = *text,
	};
	return result;
}

void symbol_to_token(char *cursor, fckc_size_t *out_len, token_category *out_category, token_any_type *out_type)
{
	// TODO: THIS FUNCTION CANNOT FAIL! The hash table is wayyyy to short for that
	// This method here relies on having a perfect set ENTERING this function
	// If we get symbols in here that we do not have a branch for, we are properly fucked!

	// TODO: Range check, but we can also just add a little buffer at the end of source for some convenience :)
	// stand-alone only symbols
	char *current = cursor;

	token_punctuator_multi_type compound = token_punctuator_multi_invalid;

	{
		token_punctuator_single_type type = token_punctuator_single_invalid;

		if (*current == '\n')
		{
			// Edge case for now... Just for now. I think I can do something better later
			*out_len      = 1;
			*out_category = token_category_punctuator_single;
			*out_type     = token_to_any(token_punctuator_single_newline);
			return;
		}

		switch (token_symbol_hash(current[0]))
		{
			{
				// single-character possibilities
				token_hashed_symbol_case_break('[', type, token_punctuator_single_lbracket);
				token_hashed_symbol_case_break(']', type, token_punctuator_single_rbracket);
				token_hashed_symbol_case_break('(', type, token_punctuator_single_lparen);
				token_hashed_symbol_case_break(')', type, token_punctuator_single_rparen);
				token_hashed_symbol_case_break('{', type, token_punctuator_single_lbrace);
				token_hashed_symbol_case_break('}', type, token_punctuator_single_rbrace);
				token_hashed_symbol_case_break('?', type, token_punctuator_single_question);
				token_hashed_symbol_case_break(';', type, token_punctuator_single_semicolon);
				token_hashed_symbol_case_break(':', type, token_punctuator_single_colon);
				token_hashed_symbol_case_break(',', type, token_punctuator_single_comma);
				token_hashed_symbol_case_break('~', type, token_punctuator_single_tilde);
			}

			{
				// multi-character possibilities
				token_hashed_symbol_case('.', type, token_punctuator_single_dot);
				token_symbol_assign_if(current[1] == '.', compound, token_punctuator_multi_ellipsis);
				break;
				token_hashed_symbol_case('+', type, token_punctuator_single_plus);
				token_symbol_assign_if(current[1] == '+', compound, token_punctuator_multi_plus_plus);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_plus_equal);
				break;
				token_hashed_symbol_case('-', type, token_punctuator_single_minus);
				token_symbol_assign_if(current[1] == '-', compound, token_punctuator_multi_minus_minus);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_minus_equal);
				token_symbol_assign_if(current[1] == '>', compound, token_punctuator_multi_arrow);
				break;
				token_hashed_symbol_case('%', type, token_punctuator_single_percent);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_percent_equal);
				break;
				token_hashed_symbol_case('*', type, token_punctuator_single_star);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_star_equal);
				break;
				token_hashed_symbol_case('/', type, token_punctuator_single_slash);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_slash_equal);
				break;
				token_hashed_symbol_case('^', type, token_punctuator_single_caret);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_caret_equal);
				break;
				token_hashed_symbol_case('&', type, token_punctuator_single_ampersand);
				token_symbol_assign_if(current[1] == '&', compound, token_punctuator_multi_ampersand_ampersand);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_ampersand_equal);
				break;
				token_hashed_symbol_case('|', type, token_punctuator_single_pipe);
				token_symbol_assign_if(current[1] == '|', compound, token_punctuator_multi_pipe_pipe);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_pipe_equal);
				break;
				token_hashed_symbol_case('!', type, token_punctuator_single_exclaim);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_exclaim_equal);
				break;
				token_hashed_symbol_case('<', type, token_punctuator_single_less);
				token_symbol_assign_if(current[1] == '<', compound, token_punctuator_multi_less_less);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_less_equal);
				break;
				token_hashed_symbol_case('>', type, token_punctuator_single_greater);
				token_symbol_assign_if(current[1] == '>', compound, token_punctuator_multi_greater_greater);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_greater_equal);
				break;
				token_hashed_symbol_case('=', type, token_punctuator_single_equal);
				token_symbol_assign_if(current[1] == '=', compound, token_punctuator_multi_equal_equal);
				break;
				token_hashed_symbol_case('#', type, token_punctuator_single_hash);
				token_symbol_assign_if(current[1] == '#', compound, token_punctuator_multi_hash_hash);
				break;
			}
		}

		fck_assert(type != token_punctuator_single_invalid);

		if (compound == token_punctuator_multi_invalid)
		{
			*out_len      = 1;
			*out_category = token_category_punctuator_single;
			*out_type     = token_to_any(type);
			return;
		}
	}
	{
		// From this point onward we are either a double or triple multi punctuator! :)
		// Except when we do not find a third dot. Oh well
		token_punctuator_multi_type type = token_punctuator_multi_invalid;

		switch (compound)
		{
		default                             : break;
		case token_punctuator_multi_ellipsis: {
			token_symbol_assign_if(current[2] == '.', type, token_punctuator_multi_ellipsis);
			*out_len      = 1;
			*out_category = token_category_punctuator_single;
			*out_type     = token_to_any(token_punctuator_single_dot);
			return;
		}
		case token_punctuator_multi_greater_greater:
			token_symbol_assign_if(current[2] == '=', type, token_punctuator_multi_greater_greater_equal);
			break;
		case token_punctuator_multi_less_less:
			token_symbol_assign_if(current[2] == '=', type, token_punctuator_multi_less_less_equal);
			break;
		}

		if (type == token_punctuator_multi_invalid)
		{
			*out_category = token_category_punctuator_multi;
			*out_len      = 2;
			*out_type     = token_to_any(compound);
			return;
		}

		*out_len      = 3;
		*out_category = token_category_punctuator_multi;
		*out_type     = token_to_any(type);
	}
}

static char *preprocessor_directive(char *begin, char *end, token_object *out_token)
{
	token_preprocessor_type type = token_preprocessor_invalid;
	const fckc_size_t       len  = end - begin;
	switch (len)
	{
	case 2:
		if (memcmp(begin, "if", len) == 0)
		{
			type = token_preprocessor_if;
		}
		break;
	case 4:
		if (memcmp(begin, "else", len) == 0)
		{
			type = token_preprocessor_else;
		}
		else if (memcmp(begin, "elif", len) == 0)
		{
			type = token_preprocessor_elif;
		}
		else if (memcmp(begin, "line", len) == 0)
		{
			type = token_preprocessor_line;
		}
		break;

	case 5:
		if (memcmp(begin, "error", len) == 0)
		{
			type = token_preprocessor_error;
		}
		else if (memcmp(begin, "ifdef", len) == 0)
		{
			type = token_preprocessor_ifdef;
		}
		else if (memcmp(begin, "endif", len) == 0)
		{
			type = token_preprocessor_endif;
		}
		else if (memcmp(begin, "undef", len) == 0)
		{
			type = token_preprocessor_undef;
		}
		else if (memcmp(begin, "embed", len) == 0)
		{
			type = token_preprocessor_embed;
		}
		break;

	case 6:
		if (memcmp(begin, "define", len) == 0)
		{
			type = token_preprocessor_define;
		}
		else if (memcmp(begin, "ifndef", len) == 0)
		{
			type = token_preprocessor_ifndef;
		}
		else if (memcmp(begin, "pragma", len) == 0)
		{
			type = token_preprocessor_pragma;
		}
		break;

	case 7:
		if (memcmp(begin, "include", len) == 0)
		{
			type = token_preprocessor_include;
		}
		// else if (memcmp(begin, "warning", len) == 0)
		//{
		//	type = token_preprocessor_warning;
		// }
		else if (memcmp(begin, "elifdef", len) == 0)
		{
			type = token_preprocessor_elifdef;
		}
		// This is actually not a directive...
		// else if (memcmp(begin, "defined", len) == 0)
		//{
		//	type = token_preprocessor_defined;
		//}
		break;

	case 8:
		if (memcmp(begin, "elifndef", len) == 0)
		{
			type = token_preprocessor_elifndef;
		}
		break;
	default: return NULL;
	}
	if (type == token_preprocessor_invalid)
	{
		return NULL;
	}

	const source_text text = source_text_from_string_length(begin, len);
	*out_token             = token_create_preprocessor(&text, type);

	return begin;
}

static void register_keyword(const char *str, token_category category, int type)
{
	fckc_size_t len  = strlen(str);
	fckc_u64    hash = fck_hash(str, len);
	fckc_u64    slot = hash % fck_arraysize(keyword_table);

	while (keyword_table[slot].raw != NULL)
	{
		slot = (slot + 1) % fck_arraysize(keyword_table);
	}

	keyword_table[slot].raw      = str;
	keyword_table[slot].len      = len;
	keyword_table[slot].category = category;
	keyword_table[slot].type     = token_to_any(type);
}

static const token_keyword_entry *find_keyword(fckc_u64 hash, const char *value, fckc_size_t len)
{
	fckc_u64 slot = hash % fck_arraysize(keyword_table);
	while (keyword_table[slot].raw != 0)
	{

		const token_keyword_entry *item = keyword_table + slot;
		if (item->len == len && memcmp(item->raw, value, len) == 0)
		{
			return &keyword_table[slot];
		}

		slot = (slot + 1) % fck_arraysize(keyword_table);
	}
	return NULL;
}

void token_keywords_init(void)
{
	register_keyword("auto", token_category_keyword_standard, token_keyword_standard_auto);
	register_keyword("break", token_category_keyword_standard, token_keyword_standard_break);
	register_keyword("case", token_category_keyword_standard, token_keyword_standard_case);
	register_keyword("char", token_category_keyword_standard, token_keyword_standard_char);
	register_keyword("const", token_category_keyword_standard, token_keyword_standard_const);
	register_keyword("continue", token_category_keyword_standard, token_keyword_standard_continue);
	register_keyword("default", token_category_keyword_standard, token_keyword_standard_default);
	register_keyword("do", token_category_keyword_standard, token_keyword_standard_do);
	register_keyword("double", token_category_keyword_standard, token_keyword_standard_double);
	register_keyword("else", token_category_keyword_standard, token_keyword_standard_else);
	register_keyword("enum", token_category_keyword_standard, token_keyword_standard_enum);
	register_keyword("extern", token_category_keyword_standard, token_keyword_standard_extern);
	register_keyword("float", token_category_keyword_standard, token_keyword_standard_float);
	register_keyword("for", token_category_keyword_standard, token_keyword_standard_for);
	register_keyword("goto", token_category_keyword_standard, token_keyword_standard_goto);
	register_keyword("if", token_category_keyword_standard, token_keyword_standard_if);
	register_keyword("int", token_category_keyword_standard, token_keyword_standard_int);
	register_keyword("long", token_category_keyword_standard, token_keyword_standard_long);
	register_keyword("register", token_category_keyword_standard, token_keyword_standard_register);
	register_keyword("return", token_category_keyword_standard, token_keyword_standard_return);
	register_keyword("short", token_category_keyword_standard, token_keyword_standard_short);
	register_keyword("signed", token_category_keyword_standard, token_keyword_standard_signed);
	register_keyword("sizeof", token_category_keyword_standard, token_keyword_standard_sizeof);
	register_keyword("static", token_category_keyword_standard, token_keyword_standard_static);
	register_keyword("struct", token_category_keyword_standard, token_keyword_standard_struct);
	register_keyword("switch", token_category_keyword_standard, token_keyword_standard_switch);
	register_keyword("typedef", token_category_keyword_standard, token_keyword_standard_typedef);
	register_keyword("union", token_category_keyword_standard, token_keyword_standard_union);
	register_keyword("unsigned", token_category_keyword_standard, token_keyword_standard_unsigned);
	register_keyword("void", token_category_keyword_standard, token_keyword_standard_void);
	register_keyword("volatile", token_category_keyword_standard, token_keyword_standard_volatile);
	register_keyword("while", token_category_keyword_standard, token_keyword_standard_while);

	// TODO: There also some aliases I should consider, such as alignof and... should I include offsetof?
	register_keyword("inline", token_category_keyword_extended, token_keyword_extended_inline);
	register_keyword("restrict", token_category_keyword_extended, token_keyword_extended_restrict);
	register_keyword("_Alignas", token_category_keyword_extended, token_keyword_extended_Alignas);
	register_keyword("_Alignof", token_category_keyword_extended, token_keyword_extended_Alignof);
	register_keyword("_Atomic", token_category_keyword_extended, token_keyword_extended_Atomic);
	register_keyword("_Bool", token_category_keyword_extended, token_keyword_extended_Bool);
	register_keyword("_Complex", token_category_keyword_extended, token_keyword_extended_Complex);
	register_keyword("_Generic", token_category_keyword_extended, token_keyword_extended_Generic);
	register_keyword("_Imaginary", token_category_keyword_extended, token_keyword_extended_Imaginary);
	register_keyword("_Noreturn", token_category_keyword_extended, token_keyword_extended_Noreturn);
	register_keyword("_Thread_local", token_category_keyword_extended, token_keyword_extended_Thread_local);
	register_keyword("_Static_assert", token_category_keyword_extended, token_keyword_extended_Static_assert);
}

// TODO: export
void tokens_print(token_soa *soa)
{
	source_text      *text;
	token            *tokens;
	const fckc_size_t count = token_soa_split(soa, &text, &tokens);

	for (fckc_size_t index = 0; index < count; index++)
	{
		const token       *tok  = tokens + index;
		const source_text *raw  = text + index;
		const char        *cstr = source_text_get(raw);
		if (tok->category == token_category_punctuator_single)
		{
			if (tok->type == token_punctuator_single_newline)
			{
				printf("\n");
				continue;
			}
			if (tok->type == token_punctuator_single_semicolon)
			{
				printf("%.*s ", to_int(raw->len), cstr);
				printf("\n");
				continue;
			}
		}
		printf("%.*s ", to_int(raw->len), cstr);
	}
}

fckc_size_t text_buffer_create(struct kll_allocator *allocator, fckc_size_t len, char **out_result)
{
	// For the sake of vectorisation
	const fckc_size_t padding   = 64;
	const fckc_size_t preferred = len + padding;

	char *buffer = (char *)kll_malloc(kll->system, preferred);
	memset(buffer + len, 0, to_size_t(preferred - len));

	*out_result = buffer;
	return preferred;
}

// static int compute_flag_mask(fckc_i128 state, fckc_i128 mask)
//{
//	const int result = fck_simd_i128_movemask_i8(fck_simd_i128_cmpeq_i8(fck_simd_i128_and(state, mask), mask));
//	return result;
// }
#define compute_flag_mask(state, mask) fck_simd_i128_movemask_i8(fck_simd_i128_cmpeq_i8(fck_simd_i128_and(state, mask), mask))

char *tokens_splice_escaped_newlines(kll_allocator *persistent, char *source, fckc_size_t len)
{
	char       *result  = (char *)kll_malloc(persistent, len + 1);
	fckc_size_t written = 0;

	const fckc_i128 nulls           = fck_simd_i128_zero();
	const fckc_i128 newline         = fck_simd_i128_set1_i8('\n');
	const fckc_i128 carriage_return = fck_simd_i128_set1_i8('\r');
	const fckc_i128 backslash       = fck_simd_i128_set1_i8('\\');

	fckc_i128 splice_carriage_return = fck_simd_i128_zero();
	fckc_i128 splice_newline         = fck_simd_i128_zero();

	int         masks[16];
	fckc_size_t batches_count = 0;

	const char *end         = source + len;
	const char *copy_from   = source;
	const char *batch_start = source;

	for (const char *cursor = source; cursor < end; cursor += 16)
	{
		const fckc_i128 original[] = {
			fck_simd_i128_loadu(cursor + 0),
			fck_simd_i128_loadu(cursor + 1),
			fck_simd_i128_loadu(cursor + 2),
		};

		const fckc_i128 eof                     = fck_simd_i128_cmpeq_i8(original[0], nulls);
		const fckc_i128 backslashes             = fck_simd_i128_cmpeq_i8(original[0], backslash);
		const fckc_i128 next_is_carriage_return = fck_simd_i128_cmpeq_i8(original[1], carriage_return);
		const fckc_i128 next_is_newline         = fck_simd_i128_cmpeq_i8(original[1], newline);
		const fckc_i128 two_ahead_is_newline    = fck_simd_i128_cmpeq_i8(original[2], newline);

		const fckc_i128 carriage_return_then_newline = fck_simd_i128_and(next_is_carriage_return, two_ahead_is_newline);
		const fckc_i128 spliced_crlf                 = fck_simd_i128_and(backslashes, carriage_return_then_newline);
		const fckc_i128 spliced_newline              = fck_simd_i128_and(backslashes, next_is_newline);

		const fckc_i128 ignored_crlf     = fck_simd_i128_or(fck_simd_i128_bsll(spliced_crlf, 1), splice_carriage_return);
		const fckc_i128 newline_splice   = fck_simd_i128_or(spliced_newline, ignored_crlf);
		const fckc_i128 ignored_newlines = fck_simd_i128_or(fck_simd_i128_bsll(newline_splice, 1), splice_newline);

		splice_carriage_return = fck_simd_i128_bsrl(spliced_crlf, 15);
		splice_newline         = fck_simd_i128_bsrl(newline_splice, 15);

		const fckc_i128 spliced_backslashes = fck_simd_i128_or(spliced_newline, spliced_crlf);
		const fckc_i128 spliced_mask        = fck_simd_i128_or(spliced_backslashes, fck_simd_i128_or(ignored_crlf, ignored_newlines));

		masks[batches_count++] = fck_simd_i128_movemask_i8(spliced_mask) & 0xFFFF;

		const int done = fck_simd_i128_movemask_i8(eof);

		if (batches_count == fck_arraysize(masks) || done)
		{
			for (fckc_size_t b = 0; b < batches_count; b++)
			{
				int         mask = masks[b];
				const char *at   = batch_start + b * 16;

				while (mask)
				{
					const int         bit       = fck_lszcnt_u32(mask);
					const char       *splice_at = at + bit;
					const fckc_size_t keep      = (fckc_size_t)(splice_at - copy_from);
					if (keep > 0)
					{
						memcpy(result + written, copy_from, keep);
						written += keep;
					}
					copy_from = splice_at + 1;
					mask      = mask & (mask - 1);
				}
			}

			batches_count = 0;
			batch_start   = cursor + 16;
		}
		if (done)
		{
			break;
		}
	}

	const fckc_size_t tail = (fckc_size_t)(end - copy_from);
	if (tail > 0)
	{
		memcpy(result + written, copy_from, tail);
		written += tail;
	}

	result[written] = '\0';
	return result;
}

token_soa *tokenise_simd(struct kll_allocator *allocator, char *source, fckc_size_t capacity)
{
	const fckc_i128 newline      = fck_simd_i128_set1_i8('\n');
	const fckc_i128 slash        = fck_simd_i128_set1_i8('/');
	const fckc_i128 star         = fck_simd_i128_set1_i8('*');
	const fckc_i128 single_quote = fck_simd_i128_set1_i8('\'');
	const fckc_i128 double_quote = fck_simd_i128_set1_i8('"');
	const fckc_i128 backslash    = fck_simd_i128_set1_i8('\\');

	const fckc_i128 space     = fck_simd_i128_set1_i8(' ');
	const fckc_i128 space_min = fck_simd_i128_set1_i8('\t' - 1);
	const fckc_i128 space_max = fck_simd_i128_set1_i8('\r' + 1);

	const fckc_i128 digit_min = fck_simd_i128_set1_i8('0' - 1);
	const fckc_i128 digit_max = fck_simd_i128_set1_i8('9' + 1);

	const fckc_i128 lower_min = fck_simd_i128_set1_i8('a' - 1);
	const fckc_i128 lower_max = fck_simd_i128_set1_i8('z' + 1);

	const fckc_i128 mask_underscore = fck_simd_i128_set1_i8('_');
	const fckc_i128 mask_dot        = fck_simd_i128_set1_i8('.');

	const fckc_i128 mask_plus  = fck_simd_i128_set1_i8('+');
	const fckc_i128 mask_minus = fck_simd_i128_set1_i8('-');
	const fckc_i128 mask_e     = fck_simd_i128_set1_i8('e');
	const fckc_i128 mask_p     = fck_simd_i128_set1_i8('p');

	const fckc_i128 mask_space = fck_simd_i128_set1_i8(chartype_space);
	const fckc_i128 mask_digit = fck_simd_i128_set1_i8(chartype_digit);
	const fckc_i128 mask_alpha = fck_simd_i128_set1_i8(chartype_alpha);
	const fckc_i128 mask_punct = fck_simd_i128_set1_i8(chartype_punct);

	//  x | ('a' - 'A') -> everything becomes 'a'
	const fckc_i128 to_lower = fck_simd_i128_set1_i8('a' - 'A');

	// x >= ' ' -> graph | max implicit (we ignore backspace)
	const fckc_i128 graph_min = fck_simd_i128_set1_i8(' ');

	union {
		struct
		{
			fckc_u8 single_quote  : 1;
			fckc_u8 double_quote  : 1;
			fckc_u8 line_comment  : 1;
			fckc_u8 block_comment : 1;
			fckc_u8 identifier    : 1;
			fckc_u8 digit         : 1;
			fckc_u8 punctuator    : 1;

			// fckc_u8 header_name : 1;
		} has;
		fckc_u8 any : 8;
	} carry = {0};

	struct
	{
		char *maybe_directive;

		char *include;
		char *preprocessor;
		char *retry;

		// Remove everything from that point on to end!
		char       *header_name_source;
		fckc_size_t header_name_token;
	} hint = {0};

	struct
	{
		fckc_i128 backslash;
		fckc_i128 es;
		fckc_i128 ps;
	} simd_carry = {
		fck_simd_i128_zero(),
		fck_simd_i128_zero(),
		fck_simd_i128_zero(),
	};

	// char(127)			-> ignored
	// [char(0); char(8)]	-> ignored
	// [char(14); char(31)]	-> ignored

	token_soa *result = token_soa_new(allocator, capacity);

	char *checkpoint = NULL;
	int   active     = 0xFFFF;

	for (char *cursor = source; /* YOLO */; cursor = cursor + 16)
	{
		struct
		{
			fckc_u16 nulls;
			fckc_u16 spaces;
			fckc_u16 alphas;
			fckc_u16 digits;
			fckc_u16 puncts;
			fckc_u16 underscores;

			// Used for numbers, might make sense to re-use them for symbols later
			fckc_u16 dots;

			// e and p are just chars
			// es and ps are the signs that follow e or p
			fckc_u16 e;
			fckc_u16 es;
			fckc_u16 p;
			fckc_u16 ps;

			fckc_u16 newlines;
			fckc_u16 double_quotes;
			fckc_u16 single_quotes;
			fckc_u16 line_comment_starts;
			fckc_u16 block_comment_starts;
			fckc_u16 block_comment_ends;
		} chunk;

		const fckc_i128 original[] = {
			fck_simd_i128_loadu(cursor + 0),
			fck_simd_i128_loadu(cursor + 1),
			fck_simd_i128_loadu(cursor + 2),
		};

		fckc_i128 chars /* = zero below in base categorisation */;
		{
			// Maybe use char constants instead. Oh well

			// if (c == ' ' || (c > space_min && c < space_max))
			const fckc_i128 is_space_char    = fck_simd_i128_cmpeq_i8(original[0], space);
			const fckc_i128 is_space_greater = fck_simd_i128_cmpgt_i8(original[0], space_min);
			const fckc_i128 is_space_less    = fck_simd_i128_cmplt_i8(original[0], space_max);
			const fckc_i128 is_space_ish     = fck_simd_i128_and(is_space_greater, is_space_less);
			const fckc_i128 is_space         = fck_simd_i128_or(is_space_char, is_space_ish);

			// if (c > digit_min && c < digit_max)
			const fckc_i128 is_digit_greater = fck_simd_i128_cmpgt_i8(original[0], digit_min);
			const fckc_i128 is_digit_less    = fck_simd_i128_cmplt_i8(original[0], digit_max);
			const fckc_i128 is_digit         = fck_simd_i128_and(is_digit_greater, is_digit_less);

			// if (to_lower(c) > lower_min && to_lower(c) < lower_max)
			const fckc_i128 as_lower         = fck_simd_i128_or(original[0], to_lower);
			const fckc_i128 is_alpha_greater = fck_simd_i128_cmpgt_i8(as_lower, lower_min);
			const fckc_i128 is_alpha_less    = fck_simd_i128_cmplt_i8(as_lower, lower_max);
			const fckc_i128 is_alpha         = fck_simd_i128_and(is_alpha_greater, is_alpha_less);

			// if (c > graph_min)
			const fckc_i128 is_graphical = fck_simd_i128_cmpgt_i8(original[0], graph_min);

			const fckc_i128 is_alnum = fck_simd_i128_or(is_digit, is_alpha);
			// Very simple, is GRAPHICAL, but NOT ALNUM -> Only punctuators are left! :)
			const fckc_i128 is_punct = fck_simd_i128_andnot(is_graphical, is_alnum);

			// Combine!
			chars = fck_simd_i128_and(is_space, mask_space);
			chars = fck_simd_i128_or(chars, fck_simd_i128_and(is_digit, mask_digit));
			chars = fck_simd_i128_or(chars, fck_simd_i128_and(is_alpha, mask_alpha));
			chars = fck_simd_i128_or(chars, fck_simd_i128_and(is_punct, mask_punct));
		}

		fckc_i128       newlines    = fck_simd_i128_cmpeq_i8(original[0], newline);
		const fckc_i128 backslashes = fck_simd_i128_cmpeq_i8(original[0], backslash);

		fckc_i128 escaped_characters;
		{
			const fckc_i128 quote_backslashes = backslashes;

			const fckc_i128 effective_backslashes = fck_simd_i128_andnot(quote_backslashes, simd_carry.backslash);
			const fckc_i128 odd_backslashes = fck_simd_prefix_xor_reset(effective_backslashes, fck_simd_i128_not(effective_backslashes));

			escaped_characters = fck_simd_i128_or(fck_simd_i128_bsll(odd_backslashes, 1), simd_carry.backslash);

			simd_carry.backslash = fck_simd_i128_bsrl(odd_backslashes, 15);
		}

		fckc_i128 e;
		fckc_i128 p;
		fckc_i128 es;
		fckc_i128 ps;
		{
			const fckc_i128 lower_case = fck_simd_i128_or(original[0], to_lower);

			e = fck_simd_i128_cmpeq_i8(lower_case, mask_e);
			p = fck_simd_i128_cmpeq_i8(lower_case, mask_p);

			const fckc_i128 next_minus = fck_simd_i128_cmpeq_i8(original[1], mask_minus);
			const fckc_i128 next_plus  = fck_simd_i128_cmpeq_i8(original[1], mask_plus);
			const fckc_i128 next_sign  = fck_simd_i128_or(next_minus, next_plus);

			// 0x 0 0 0 0 0 0 0 0 - 0 0 0 0 0 0 0 FF
			es = fck_simd_i128_and(e, next_sign);
			ps = fck_simd_i128_and(p, next_sign);

			// We need to remember the carry since the unshifted version is what needs to get carried
			fckc_i128 ces = simd_carry.es;
			fckc_i128 cps = simd_carry.ps;

			simd_carry.es = fck_simd_i128_bsrl(es, 15);
			simd_carry.ps = fck_simd_i128_bsrl(ps, 15);

			// 0x 0 0 0 0 0 0 0 0 - 0 0 0 0 0 0 0 00 | FF 0 0 0 0 0 0 0 - 0 0 0 0 0 0 0
			es = fck_simd_i128_or(fck_simd_i128_bsll(es, 1), ces);
			ps = fck_simd_i128_or(fck_simd_i128_bsll(ps, 1), cps);

			// exponent  = e_or_p;
			//  Otherwise this is allowed
			//  1e+2 // Can have signs
			//
			//  Ox prefix allows this
			//  0x1e // Can NOT have signs
			//  0x1p+2 // Can have signs
			/// exponent = fck_simd_i128_or(exponent, fck_simd_i128_bsll(fck_simd_i128_and(e_or_p, next_sign), 1));
		}

		const fckc_i128 double_quotes   = fck_simd_i128_andnot(fck_simd_i128_cmpeq_i8(original[0], double_quote), escaped_characters);
		const fckc_i128 single_quotes   = fck_simd_i128_andnot(fck_simd_i128_cmpeq_i8(original[0], single_quote), escaped_characters);
		const fckc_i128 current_slashes = fck_simd_i128_cmpeq_i8(original[0], slash);
		const fckc_i128 current_stars   = fck_simd_i128_cmpeq_i8(original[0], star);

		const fckc_i128 next_slashes = fck_simd_i128_cmpeq_i8(original[1], slash);
		const fckc_i128 next_stars   = fck_simd_i128_cmpeq_i8(original[1], star);

		const fckc_i128 line_comment_starts  = fck_simd_i128_and(current_slashes, next_slashes);
		const fckc_i128 block_comment_starts = fck_simd_i128_and(current_slashes, next_stars);
		const fckc_i128 block_comment_ends   = fck_simd_i128_and(current_stars, next_slashes);

		chunk.nulls       = to_u16(fck_simd_i128_movemask_i8(fck_simd_i128_cmpeq_i8(original[0], fck_simd_i128_zero())));
		chunk.spaces      = to_u16(compute_flag_mask(chars, mask_space));
		chunk.alphas      = to_u16(compute_flag_mask(chars, mask_alpha));
		chunk.digits      = to_u16(compute_flag_mask(chars, mask_digit));
		chunk.puncts      = to_u16(compute_flag_mask(chars, mask_punct));
		chunk.underscores = to_u16(fck_simd_i128_movemask_i8(fck_simd_i128_cmpeq_i8(original[0], mask_underscore)));
		chunk.dots        = to_u16(fck_simd_i128_movemask_i8(fck_simd_i128_cmpeq_i8(original[0], mask_dot)));
		chunk.e           = to_u16(fck_simd_i128_movemask_i8(e));
		chunk.p           = to_u16(fck_simd_i128_movemask_i8(p));
		chunk.es          = to_u16(fck_simd_i128_movemask_i8(es));
		chunk.ps          = to_u16(fck_simd_i128_movemask_i8(ps));
		// chunk.plus  = fck_simd_i128_movemask_i8(minuses);
		// chunk.minus = fck_simd_i128_movemask_i8(minuses);

		chunk.newlines = to_u16(fck_simd_i128_movemask_i8(newlines));

		// If all of this is faster, I deserve a cookie
		chunk.double_quotes        = to_u16(fck_simd_i128_movemask_i8(double_quotes));
		chunk.single_quotes        = to_u16(fck_simd_i128_movemask_i8(single_quotes));
		chunk.line_comment_starts  = to_u16(fck_simd_i128_movemask_i8(line_comment_starts));
		chunk.block_comment_starts = to_u16(fck_simd_i128_movemask_i8(block_comment_starts));
		chunk.block_comment_ends   = to_u16(fck_simd_i128_movemask_i8(block_comment_ends));

		// We handle these bad boys outside of puncts!
		// TODO: Remove comments
		chunk.puncts = to_u16(chunk.puncts & ~chunk.double_quotes);
		chunk.puncts = to_u16(chunk.puncts & ~chunk.single_quotes);
		// These sequences can never occur outside of comment-context, right?
		chunk.puncts = to_u16(chunk.puncts & ~chunk.line_comment_starts);
		chunk.puncts = to_u16(chunk.puncts & ~chunk.block_comment_starts);
		chunk.puncts = to_u16(chunk.puncts & ~chunk.block_comment_ends);

		chunk.puncts = to_u16(chunk.puncts | chunk.newlines);
		{
			// OHHH, I hate this. I hate this so much
			const int identifier_characters = chunk.alphas | chunk.underscores | chunk.digits;
			const int decimal_characters    = chunk.digits | chunk.alphas | chunk.underscores | chunk.dots;
			const int punct_characters      = chunk.puncts & ~chunk.underscores;

			const int token_starts = chunk.alphas | chunk.digits | chunk.puncts | chunk.double_quotes | chunk.single_quotes |
			                         chunk.line_comment_starts | chunk.block_comment_starts | chunk.block_comment_ends;

			const int resume_mask = active;
			int       mask        = token_starts & active;

			active = 0xFFFF;

			while (mask || checkpoint)
			{
				const int is_new_token = (checkpoint == NULL);
				const int index        = is_new_token ? fck_lszcnt_u32(mask) : 0;
				const int bit          = 1 << index;
				char     *raw          = is_new_token ? (cursor + index) : checkpoint;

				int smear = is_new_token ? (bit - 1) : 0;

				const fckc_size_t span = result->count;

				tokenise_state_type state = tokenise_state_none;
				conditional_switch
				{
					// conditional_case(hint.header_name, state, tokenise_state_header_name);

					if (!is_new_token)
					{
						checkpoint = NULL; // carry.any != 0, I think!
						conditional_case(carry.has.line_comment, state, tokenise_state_line_comment);
						conditional_case(carry.has.block_comment, state, tokenise_state_block_comment);
						conditional_case(carry.has.single_quote, state, tokenise_state_char_literal);
						conditional_case(carry.has.double_quote, state, tokenise_state_string_literal);
						conditional_case(carry.has.identifier, state, tokenise_state_pp_or_id_or_keyword);
						conditional_case(carry.has.digit, state, tokenise_state_number);
						conditional_case(carry.has.punctuator, state, tokenise_state_symbol);
						break;
					}
					else
					{
						conditional_case(chunk.line_comment_starts & bit, state, tokenise_state_line_comment);
						conditional_case(chunk.block_comment_starts & bit, state, tokenise_state_block_comment);
						conditional_case(chunk.single_quotes & bit, state, tokenise_state_char_literal);
						conditional_case(chunk.double_quotes & bit, state, tokenise_state_string_literal);
						conditional_case((chunk.alphas | chunk.underscores) & bit, state, tokenise_state_pp_or_id_or_keyword);
						conditional_case(chunk.digits & bit, state, tokenise_state_number);
						// Well, this sucks...
						conditional_case((chunk.dots & bit) && fck_isdigit(cursor[index + 1]), state, tokenise_state_number);

						conditional_case(chunk.puncts & bit, state, tokenise_state_symbol);
					}
				}
				carry.any = 0;

				switch (state)
				{
				case tokenise_state_pp_or_id_or_keyword: {
					// This case is plagued with really weird state duplication
					// Such as preprocessor and having the same info encoded in the token category/type

					const int rest     = identifier_characters | smear;
					const int consumed = fck_lsocnt_u32(rest);

					carry.has.identifier = (consumed == 16);
					if (!carry.has.identifier)
					{
						char *end = cursor + consumed;

						token_object created = {0};

						char *preprocessor = NULL;
						// If check whether the next identifier string is a preprocessor-related
						// AND we are NOT already in a preprocessor
						if (hint.maybe_directive && !hint.preprocessor)
						{
							// We hit a '#', let's see if we got a preprocessor item
							preprocessor = preprocessor_directive(raw, end, &created);
						}

						if (!preprocessor)
						{
							// We did not, bummer - Let's see if it is a keyword
							const fckc_size_t          len   = to_size_t(end - raw);
							const source_text          text  = source_text_from_string_length(raw, len);
							const fckc_u64             hash  = fck_hash(raw, len);
							const token_keyword_entry *entry = find_keyword(hash, raw, len);
							// if we received #, run [raw, end] through preprocessor and be done with it!
							if (entry)
							{
								created = token_create_any(&text, entry->category, entry->type);
							}
							else
							{
								if (hint.preprocessor && len == 7 && memcmp(raw, "defined", len) == 0)
								{
									// AN ABSOLUTE FUCKING MAD EDGE CASE, ISN'T IT?!
									created = token_create_preprocessor(&text, token_preprocessor_defined);
								}
								else
								{
									token_common_type type = token_common_identifier;

									// If we have anything space like RIGHT AT THE END OF AN IDENTIFIER, remember it!
									type = fck_isspace(*(raw + len)) ? type | token_common_has_post_space : type;

									// Nope, no keyword, and no.. fucking edge case so it was an identifier
									created = token_create_common(&text, type);
								}
							}
							token_soa_add_from_object(allocator, &result, created);
						}
						else
						{
							// YAY - I guess
							// Let's... Remember the preprocessor
							hint.preprocessor = preprocessor;

							source_text      *text;
							token            *tok;
							const fckc_size_t count = token_soa_split(result, &text, &tok);
							fck_assert(count);

							token *last = tok + count - 1;
							fck_assert(last->category == token_category_punctuator_single && last->type == token_punctuator_single_hash);
							last->category  = created.category;
							last->type      = created.type;
							// TODO: We are currently just priting the preprocessor directive without #
							// since we can have "#    define" we need to re-calculate the text's len! :)
							text[count - 1] = created.text;

							//  Since we received a match on preprocessor, let's clear the hash
							if (created.type == token_preprocessor_include)
							{
								hint.include            = raw;
								hint.header_name_source = NULL;
								hint.header_name_token  = 0;
							}
						}

						// In any case, we clean up the directive_source hint
						// Because, we already processed a hash ('#')-identifier sequence
						// Nothing else can happen on that part...

						// We either know or do not know we are a directive know
						// We also know if we are include or not. MORE HINT PROCESSING!!
						hint.maybe_directive = NULL;
					}
					mask = mask & (~0U << consumed);
					break;
				}

				case tokenise_state_symbol: {
					// We only care about ctype size for now.
					static const fckc_u8 valid_symbol_chars[128] = {
						['\n'] = 1, ['['] = 1, [']'] = 1, ['('] = 1, [')'] = 1, ['{'] = 1, ['}'] = 1, ['?'] = 1, [';'] = 1,
						[':'] = 1,  [','] = 1, ['~'] = 1, ['.'] = 1, ['+'] = 1, ['-'] = 1, ['%'] = 1, ['*'] = 1, ['/'] = 1,
						['^'] = 1,  ['&'] = 1, ['|'] = 1, ['!'] = 1, ['<'] = 1, ['>'] = 1, ['='] = 1, ['#'] = 1,
					};

					const int rest     = punct_characters | smear;
					const int consumed = (int)fck_lsocnt_u32(rest);

					mask = mask & (~0U << consumed);

					carry.has.punctuator = (consumed == 16);
					if (carry.has.punctuator)
					{
						break;
					}

					char *end = cursor + consumed;

					token_category category;
					token_any_type punct_type;

					for (char *at = raw; at < end;)
					{
						if (!valid_symbol_chars[to_int(*at)])
						{
							const source_text text = source_text_from_string_length(at, 1);
							token_soa_add_from_object(allocator, &result, token_create_invalid(&text));
							fck_assert(0);
							at = at + 1;
							continue;
						}

						fckc_size_t token_length = 0;
						symbol_to_token(at, &token_length, &category, &punct_type);

						// Newline terminates preprocessor!

						if (category == token_category_punctuator_single && punct_type == to_int(token_punctuator_single_newline))
						{
							// This branch here terminates the preprocessor since we are done
							// BUT, we also tokenise newlines ONLY as a hint tobe done with the directive
							// In any other cases, we do not have and want newline
							if (hint.preprocessor)
							{
								hint.preprocessor      = NULL;
								// A new-line symbol can clear directive source... so... "#\n"... YES!
								hint.maybe_directive   = NULL;
								const source_text text = source_text_from_string_length(at, token_length);
								token_soa_add_from_object(allocator, &result, token_create_any(&text, category, punct_type));
							}
						}
						else
						{
							const source_text text = source_text_from_string_length(at, token_length);
							token_soa_add_from_object(allocator, &result, token_create_any(&text, category, punct_type));
						}

						at = at + token_length;
					}

					// We just care about the last hash - If any
					// If we get ANY_SYMBOL HASH ANY_SYMBOL - we are out by any definition
					if (category == token_category_punctuator_single && punct_type == token_to_any(token_punctuator_single_hash))
					{
						hint.maybe_directive = end - 1;
					}
					else
					{
						// Can really ANY symbol clear this... NOPE
						// hint.directive_source = NULL;
					}
					// hint.directive_source = punct_type == token_punctuator_hash ? end - 1 : NULL;

					if (category != token_category_punctuator_single || punct_type != token_to_any(token_punctuator_single_dot))
					{
						break;
					}
					if (!fck_isdigit(*end))
					{
						break;
					}

					result->count = result->count - 1;

					raw   = end - 1;
					smear = (1 << consumed) - 1;
					// FALL THROUGH BABYYY!!
				}
				case tokenise_state_number: {
					// Holy shit. All this really sucks...
					// ALL OF THIS SHIT IS BROKEN!!!
					// TODO: FIX IT
					int rest = decimal_characters | smear;

					// For both float and int
					const int is_hex = (raw[0] == '0' && (raw[1] | 0x20) == 'x');
					// TODO: ... raw[0] == '0' -> octal... FUCKING CHRIST!!
					// TODO: ... raw[1] == 'b' -> binary... FUCKING CHRIST * 2!!
					if (is_hex)
					{
						rest = rest | chunk.p | chunk.ps;
					}
					else
					{
						rest = rest | chunk.e | chunk.es;
					}

					const int consumed = (int)fck_lsocnt_u32(rest);

					carry.has.digit = (consumed == 16);
					if (!carry.has.digit)
					{
						// What a fucking nightmare...
						const char exponent_char = is_hex ? 'p' : 'e';

						int decimal = 0;

						const char       *end = cursor + consumed;
						const fckc_size_t len = to_size_t(end - raw);
						(void)len;
						for (const char *current = raw; current != end; current++)
						{
							const char c = *current;
							if (c == '.' || (c | 0x20) == exponent_char)
							{
								decimal = 1;
								break;
							}
						}

						const source_text         text = source_text_from_string_string(raw, end);
						const token_constant_type type = decimal ? token_constant_decimal : token_constant_integer;
						token_soa_add_from_object(allocator, &result, token_create_constant(&text, type));
					}

					mask = mask & (~0U << consumed);
					break;
				}

				case tokenise_state_line_comment: {
					// TODO: There has to be a nicer way for the closing part
					const int closing = (chunk.newlines | chunk.nulls) & (is_new_token ? (~0U << (index + 2)) : 0xFFFF);

					// Line comment gets TERMINATED by newline, but we cannot skip processing newline. SAD
					const int         consumed = (int)fck_lszcnt_u32(closing);
					const char       *end      = cursor + consumed;
					const fckc_size_t len      = to_size_t(end - raw);
					(void)len;

					carry.has.line_comment = (closing == 0);
					if (!carry.has.line_comment)
					{
						// We should never inject symbols for convenience
						// const source_text text = source_text_from_string_length(end - 1, 1);
						// token_soa_add_from_object(&result, token_create_punctuator(&text, token_punctuator_newline));
					}

					mask = mask & (~0U << consumed);
					break;
				}

				case tokenise_state_block_comment: {
					// TODO: There has to be a nicer way for the closing part
					const int closing = (chunk.block_comment_ends | chunk.nulls) & (is_new_token ? (~0U << (index + 2)) : resume_mask);

					const int         consumed = (int)fck_lszcnt_u32(closing) + 2;
					const char       *end      = cursor + consumed;
					const fckc_size_t len      = to_size_t(end - raw);
					(void)len;

					carry.has.block_comment = (closing == 0);
					if (carry.has.block_comment)
					{
						if (is_new_token && index == 15)
						{
							active = 0xFFFE;
						}
					}
					else
					{
						if (consumed > 16)
						{
							active = 0xFFFE;
							mask   = 0;
						}
						else
						{
							// const source_text text = source_text_from_string_length(end, 1);
							// token_soa_add_from_object(&result, token_create_punctuator(&text, token_punctuator_newline));
						}
					}

					mask = mask & (~0U << consumed);
					break;
				}

				case tokenise_state_string_literal: {
					// TODO: There has to be a nicer way for the closing part
					const int closing = (chunk.double_quotes | chunk.nulls) & (is_new_token ? (~0U << (index + 1)) : 0xFFFF);

					const int consumed = (int)fck_lszcnt_u32(closing) + 1;

					carry.has.double_quote = (closing == 0);
					if (!carry.has.double_quote)
					{
						const char       *end  = cursor + consumed;
						const source_text text = source_text_from_string_string(raw + 1, end - 1);
						token_soa_add_from_object(allocator, &result, token_create_constant(&text, token_constant_string));
					}

					mask = mask & (~0U << consumed);
					break;
				}

				case tokenise_state_char_literal: {
					// TODO: There has to be a nicer way for the closing part
					const int closing = (chunk.single_quotes | chunk.nulls) & (is_new_token ? (~0U << (index + 1)) : 0xFFFF);

					const int consumed = (int)fck_lszcnt_u32(closing) + 1;

					carry.has.single_quote = (closing == 0);
					if (!carry.has.single_quote)
					{
						const char       *end  = cursor + consumed;
						const source_text text = source_text_from_string_string(raw + 1, end - 1);
						token_soa_add_from_object(allocator, &result, token_create_constant(&text, token_constant_char));
					}

					mask = mask & (~0U << consumed);
					break;
				}

				case tokenise_state_none:
				default                 : {
					mask = mask & (mask - 1);
					// Maybe assert cause we definitely missed something
					break;
				}
				}

				// This hint acts kinda like a case, but observant... right? Should it? FUCK
				// Let's keep it here for now, we can always integrate it better later.
				// I forgot why I wrote it like this, but fuck it
				if (hint.include)
				{
					if (hint.header_name_source == NULL)
					{
						token            *tokens;
						const fckc_size_t count = token_soa_split(result, NULL, &tokens);

						for (fckc_size_t index = span; index < count; index++)
						{
							token *token = tokens + index;
							if (token->category == token_category_punctuator_single && token->type == token_punctuator_single_newline)
							{
								hint.include = NULL;
								break;
							}
							if (token->category == token_category_punctuator_single && token->type == token_punctuator_single_less)
							{
								// We consume the tokens since we just post-process them into a different token!
								hint.header_name_source = raw + 1;
								hint.header_name_token  = index;
								break;
							}

							// Easy... constant string becomes the header name..
							if (token->category == token_category_constant && token->type == token_constant_string)
							{
								token->category = token_category_preprocessor;
								token->type     = token_preprocessor_header_name;

								hint.include            = NULL;
								hint.header_name_source = NULL;
								hint.header_name_token  = 0;
								break;
							}
						}
					}
					else
					{
						source_text      *sources;
						token            *tokens;
						const fckc_size_t count = token_soa_split(result, &sources, &tokens);

						for (fckc_size_t index = span; index < count; index++)
						{
							token *token = tokens + index;
							if (token->category == token_category_punctuator_single && token->type == token_punctuator_single_newline)
							{
								hint.include = NULL;
								break;
							}
							if (token->category == token_category_punctuator_single && token->type == token_punctuator_single_greater)
							{
								// [hint.header_name_token; index]	-> Need to get removed
								// ]index; count[					-> Need to get added again (moved)
								result->count = hint.header_name_token;

								const source_text  text     = source_text_from_string_string(hint.header_name_source, raw);
								const token_object pp_token = token_create_preprocessor(&text, token_preprocessor_header_name);
								token_soa_add_from_object(allocator, &result, pp_token);

								for (index = index + 1; index < count; index++)
								{
									token_soa_add(allocator, &result, sources + index, tokens + index);
								}

								// I keep it clean just for now, just in case
								// Not all of them need to get zeroed!
								hint.include            = NULL;
								hint.header_name_source = NULL;
								hint.header_name_token  = 0;
								break;
							}
						}
					}
				}

				if (carry.any)
				{
					if (hint.retry)
					{
						checkpoint = hint.retry;
						hint.retry = NULL;
						continue;
					}
					else
					{
						checkpoint = raw;
						break;
					}
				}
			}
		}
		if (chunk.nulls)
		{
			break;
		}
	}

	return result;
}

static struct token_soa *gen_tokensise_buffer(struct kll_allocator *persistent, struct kll_arena *temp, char *source, fckc_size_t len)
{
	if (!tokeniser_up_and_running)
	{
		token_keywords_init();
		tokeniser_up_and_running = 1;
	}

	char             *simd_source;
	const fckc_size_t simd_len = text_buffer_create((kll_allocator *)temp, len, &simd_source);
	memset(simd_source, 0, simd_len);
	memcpy(simd_source, source, len);

	// Persistent text!
	char *spliced_source = tokens_splice_escaped_newlines(persistent, simd_source, simd_len);

	// Peristent tokens!
	token_soa *soa = tokenise_simd(persistent, spliced_source, 512);

	const source_text *text;
	const token       *tokens;
	const fckc_size_t  count = token_soa_split_const(soa, &text, &tokens);
	for (fckc_size_t index = 0; index < count; index++)
	{
		if (token_is(tokens[index], token_category_punctuator_multi, token_punctuator_multi_hash_hash))
		{
			const source_text *current = text + index;
			const char        *raw     = source_text_get(current);
			if (current->len == 2)
			{
				if (raw[0] == '#' && raw[1] != '#')
				{
					break;
				}
			}
		}
	}

	// const source_text raw = {0};
	// const token       tok = {0};
	// for (fckc_size_t index = 0; index < sizeof(fckc_i128); index++)
	//{
	//	token_soa_add(persistent, &soa, &raw, &tok);
	// }

	{
		const source_text raw = source_text_from_literal("\n");
		const token       tok = make_token(token_category_punctuator_single, token_punctuator_single_newline);
		token_soa_add(persistent, &soa, &raw, &tok);
	}

	return soa;
}

#include "gen_database.h"

gen_database *gen_database_new(struct kll_allocator *allocator)
{
	kll_arena *lifetime = kll->arena->create(allocator, 1 << 16);
	kll_arena *temp     = kll->arena->create(allocator, 1 << 12);

	gen_database *database;
	database            = (gen_database *)kll_malloc(lifetime, sizeof(*database));
	database->allocator = allocator;
	database->lifetime  = lifetime;
	database->temp      = temp;
	database->entries   = fck_set_new(gen_entry, allocator, 512);
	return database;
}

void gen_database_delete(gen_database *database)
{
	if (database->entries)
	{
		fck_set_destroy(database->entries);
	}
	kll->arena->destroy(database->temp);
	kll->arena->destroy(database->lifetime);
}

const gen_entry *gen_tokenise_from_file(gen_database *database, const char *name, const char *path)
{
	kll_reset(database->temp);

	fck_file file = os->fs->open(path, "rb");
	fck_assert(os->fs->is_valid(file));

	fckc_i64 size = os->fs->size(file);

	char             *buffer = kll_malloc(database->temp, size + 1);
	const fckc_size_t result = os->fs->read(file, (void *)(buffer), size);
	fck_assert(to_i64(result) == size);
	buffer[size] = '\0';

	// UTF-8 Byte Order Mark (BOM) (EF BB BF)
	if (result >= 3 && (unsigned char)buffer[0] == 0xEF && (unsigned char)buffer[1] == 0xBB && (unsigned char)buffer[2] == 0xBF)
	{
		buffer = buffer + 3;
		size   = size - 3;
	}

	token_soa *soa = gen_tokensise_buffer(database->allocator, database->temp, buffer, size);
	if (soa)
	{
		name = kll_format(database->lifetime, "%s", name);
		path = kll_format(database->lifetime, "%s", path);

		const fckc_u64    hash   = fck_hash(name, strlen(name));
		const fckc_size_t result = fck_set_find(database->entries, hash);
		// fck_assert(result == 0);

		gen_entry *entry = &fck_set_at(database->entries, hash);
		entry->hash      = hash;
		entry->name      = name;
		entry->path      = path;
		entry->soa       = soa;
		return entry;
		// tokens_print(soa);
	}
	return NULL;
}

const gen_entry *gen_database_get(gen_database *database, const char *name, fckc_size_t len)
{
	const fckc_u64    hash   = fck_hash(name, len);
	const fckc_size_t result = fck_set_find(database->entries, hash);
	if (result)
	{
		const gen_entry *entry = database->entries + result - 1;
		return entry;
	}
	return NULL;
}

const gen_entry *gen_database_get_from_cstring(struct gen_database *database, const char *name)
{
	return gen_database_get(database, name, strlen(name));
}

struct token_soa *gen_tokensise(struct kll_allocator *persistent, struct kll_arena *temp, char *source, fckc_size_t len)
{
	token_soa *soa = gen_tokensise_buffer(persistent, temp, source, len);
	return soa;
}

struct token_soa *gen_tokenise_encapsulate(kll_arena *arena, source_text lhs, source_text centre, source_text rhs)
{
	fck_assert(lhs.len != 0 && centre.len != 0 && rhs.len != 0 && "I honestly do not care if you dislike this assert");

	const fckc_size_t total  = lhs.len + rhs.len + centre.len + 16;
	char             *buffer = (char *)kll_malloc(arena, total);
	memcpy(buffer + 0, source_text_get(&lhs), lhs.len);
	memcpy(buffer + lhs.len, source_text_get(&centre), centre.len);
	memcpy(buffer + lhs.len + centre.len, source_text_get(&rhs), rhs.len);
	token_soa *soa = tokenise_simd(kll_as_allocator(arena), buffer, 1);
	return soa;
}

struct token_soa *gen_tokenise_glue(kll_arena *arena, source_text lhs, source_text rhs)
{
	fck_assert(lhs.len != 0 && rhs.len != 0 && "I honestly do not care if you dislike this assert");

	const fckc_size_t total  = lhs.len + rhs.len + 16;
	char             *buffer = (char *)kll_malloc(arena, total);
	memcpy(buffer + 0, source_text_get(&lhs), lhs.len);
	memcpy(buffer + lhs.len, source_text_get(&rhs), rhs.len);
	token_soa *soa = tokenise_simd(kll_as_allocator(arena), buffer, 1);
	return soa;
}