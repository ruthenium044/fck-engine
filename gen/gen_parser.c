#include "gen_parser.h"

#include <fckc_assert.h>

#include "gen_database.h"
#include "gen_tokeniser.h"

#include <kll.h>
#include <kll_malloc.h>

#include <fck_set.h>

#include <fck_dynarr.h>

#include <fckc_simd.h>

#include <fckc_bits.h>

typedef struct gen_parser
{
	gen_database *gendb;

	const struct token_soa *soa;

	fckc_size_t cursor;
	fckc_size_t begin;
	fckc_size_t end;

	struct token_soa *result;
} gen_parser;

#define gen_parser_for(parser) for ((parser)->cursor = (parser)->begin; (parser)->cursor < (parser)->end; (parser)->cursor++)

typedef struct gen_parse_view
{
	const source_text *source;
	const token       *token;
	const fckc_size_t  count;
} gen_parse_view;

static gen_parse_view gen_view_slice(const gen_parse_view *view, fckc_size_t increment)
{
	if (increment > view->count)
	{
		return (gen_parse_view){0};
	}

	const gen_parse_view result = {
		.source = view->source + increment,
		.token  = view->token + increment,
		.count  = view->count - increment,
	};
	return result;
}

static gen_parse_view gen_view(const gen_parser *parser, token_category category)
{
	const source_text *source;
	const token       *tokens;
	const fckc_size_t  count = token_soa_split_const(parser->soa, &source, &tokens);
	fck_assert(count <= parser->end);

	const token *token = tokens + parser->cursor;
	fck_assert(token->category == category);

	const gen_parse_view view = {
		.source = source + parser->cursor,
		.token  = tokens + parser->cursor,
		.count  = count - parser->cursor,
	};
	return view;
}

#define fck_swar_low  0x0101010101010101ULL
#define fck_swar_high 0x8080808080808080ULL

// all the gen_find functions, 0 not found, any non-zero value needs to get minused with 1 -> success
static inline fckc_size_t gen_find_u8(fckc_size_t accumulator, const token *target, fckc_u8 needle)
{
	token tok;
	memcpy(&tok, &needle, sizeof(tok));

	if (target->category != tok.category)
	{
		return 0;
	}
	if (target->type != tok.type)
	{
		return 0;
	}
	return accumulator + 1;
}

static inline fckc_size_t gen_find_u16(fckc_size_t accumulator, const token *target, const fckc_size_t count, fckc_u8 needle)
{
	fckc_u16 tokens;

	const fckc_size_t size = sizeof(tokens);
	fck_assert(count >= size && count < (size << 1) && "We only want to work between [2; 4[");
	memcpy(&tokens, target, size);

	const fckc_u16 splat = to_u16(needle) * to_u16(fck_swar_low);

	const fckc_u16 diff = tokens ^ splat;
	const fckc_u16 hit  = (diff - to_u16(fck_swar_low)) & ~diff & to_u16(fck_swar_high);

	if (hit)
	{
		const int cnt = fck_lszcnt_u32(hit);
		const int at  = cnt >> 3;
		return accumulator + at + 1;
	}
	accumulator = accumulator + size;

	const fckc_size_t rest = count - size;
	if (rest >= sizeof(fckc_u8))
	{
		return gen_find_u8(accumulator, target + size, needle);
	}
	return 0;
}

static inline fckc_size_t gen_find_u32(fckc_size_t accumulator, const token *target, const fckc_size_t count, fckc_u8 needle)
{
	fckc_u32 tokens;

	const fckc_size_t size = sizeof(tokens);
	fck_assert(count >= size && count < (size << 1) && "We only want to work between [4; 8[");
	memcpy(&tokens, target, size);

	const fckc_u32 splat = to_u32(needle) * to_u32(fck_swar_low);

	const fckc_u32 diff = tokens ^ splat;
	const fckc_u32 hit  = (diff - to_u32(fck_swar_low)) & ~diff & to_u32(fck_swar_high);

	if (hit)
	{
		const int cnt = fck_lszcnt_u32(hit);
		const int at  = cnt >> 3;
		return accumulator + at + 1;
	}
	accumulator = accumulator + size;

	const fckc_size_t rest = count - size;
	if (rest >= sizeof(fckc_u16))
	{
		return gen_find_u16(accumulator, target + size, rest, needle);
	}
	if (rest >= sizeof(fckc_u8))
	{
		return gen_find_u8(accumulator, target + size, needle);
	}
	return 0;
}

static inline fckc_size_t gen_find_u64(fckc_size_t accumulator, const token *target, const fckc_size_t count, fckc_u8 needle)
{
	fckc_u64 tokens;

	const fckc_size_t size = sizeof(tokens);
	fck_assert(count >= size && count < (size << 1) && "We only want to work between [8; 16[");
	memcpy(&tokens, target, size);

	const fckc_u64 splat = to_u64(needle) * fck_swar_low;

	const fckc_u64 diff = tokens ^ splat;
	const fckc_u64 hit  = (diff - fck_swar_low) & ~diff & fck_swar_high;

	if (hit)
	{
		const int cnt = fck_lszcnt_u64(hit);
		const int at  = cnt >> 3;
		return accumulator + at + 1;
	}
	accumulator = accumulator + size;

	const fckc_size_t rest = count - size;
	if (rest >= sizeof(fckc_u32))
	{
		return gen_find_u32(accumulator, target + size, rest, needle);
	}
	if (rest >= sizeof(fckc_u16))
	{
		return gen_find_u16(accumulator, target + size, rest, needle);
	}
	if (rest >= sizeof(fckc_u8))
	{
		return gen_find_u8(accumulator, target + size, needle);
	}
	return 0;
}

static inline fckc_size_t gen_find(const gen_parse_view *view, token tok)
{
	const fckc_size_t slack = view->count % 16;
	const fckc_size_t simd  = view->count - slack;

	fckc_u8 needle;
	memcpy(&needle, &tok, sizeof(tok));

	// TODO: Throughput might be better if we go with two chunks rather than 1
	fckc_size_t index = 0;
	for (; index < simd; index = index + sizeof(fckc_i128))
	{
		const token *current = view->token + index;

		const fckc_i128 prefix = fck_simd_i128_set1_i8(needle);
		const fckc_i128 tokens = fck_simd_i128_loadu(current);
		const fckc_i128 cmp    = fck_simd_i128_cmpeq_i8(prefix, tokens);
		const fckc_u16  mask   = to_u16(fck_simd_i128_movemask_i8(cmp));
		if (mask)
		{
			const int result = fck_lszcnt_u32(mask);
			return index + result + 1;
		}
	}

	const token *next = view->token + index;

	if (slack >= sizeof(fckc_u64))
	{
		return gen_find_u64(index, next, slack, needle);
	}
	if (slack >= sizeof(fckc_u32))
	{
		return gen_find_u32(index, next, slack, needle);
	}
	if (slack >= sizeof(fckc_u16))
	{
		return gen_find_u16(index, next, slack, needle);
	}
	if (slack >= sizeof(fckc_u8))
	{
		return gen_find_u8(index, next, needle);
	}
	return 0;
}

static inline void gen_parse_common(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_common);

	fck_assert(view.token->type == token_common_identifier);
	// ...
}

static inline void gen_parse_keyword_standard(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_keyword_standard);
	switch (view.token->type)
	{
	default:
		fck_fail;
		break;
	case token_keyword_standard_auto:
		break;
	case token_keyword_standard_break:
		break;
	case token_keyword_standard_case:
		break;
	case token_keyword_standard_char:
		break;
	case token_keyword_standard_const:
		break;
	case token_keyword_standard_continue:
		break;
	case token_keyword_standard_default:
		break;
	case token_keyword_standard_do:
		break;
	case token_keyword_standard_double:
		break;
	case token_keyword_standard_else:
		break;
	case token_keyword_standard_enum:
		break;
	case token_keyword_standard_extern:
		break;
	case token_keyword_standard_float:
		break;
	case token_keyword_standard_for:
		break;
	case token_keyword_standard_goto:
		break;
	case token_keyword_standard_if:
		break;
	case token_keyword_standard_int:
		break;
	case token_keyword_standard_long:
		break;
	case token_keyword_standard_register:
		break;
	case token_keyword_standard_return:
		break;
	case token_keyword_standard_short:
		break;
	case token_keyword_standard_signed:
		break;
	case token_keyword_standard_sizeof:
		break;
	case token_keyword_standard_static:
		break;
	case token_keyword_standard_struct:
		break;
	case token_keyword_standard_switch:
		break;
	case token_keyword_standard_typedef:
		break;
	case token_keyword_standard_union:
		break;
	case token_keyword_standard_unsigned:
		break;
	case token_keyword_standard_void:
		break;
	case token_keyword_standard_volatile:
		break;
	case token_keyword_standard_while:
		break;
	}
}

static inline void gen_parse_keyword_extended(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_keyword_extended);
	switch (view.token->type)
	{
	default:
		fck_fail;
		break;
	case token_keyword_extended_inline:
		break;
	case token_keyword_extended_restrict:
		break;
	case token_keyword_extended_Alignas:
		break;
	case token_keyword_extended_Alignof:
		break;
	case token_keyword_extended_Atomic:
		break;
	case token_keyword_extended_Bool:
		break;
	case token_keyword_extended_Complex:
		break;
	case token_keyword_extended_Generic:
		break;
	case token_keyword_extended_Imaginary:
		break;
	case token_keyword_extended_Noreturn:
		break;
	case token_keyword_extended_Thread_local:
		break;
	case token_keyword_extended_Static_assert:
		break;
	}
}

static inline void gen_parse_constant(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_constant);
	switch (view.token->type)
	{
	default:
		fck_fail;
		break;
	case token_constant_string:
		break;
	case token_constant_char:
		break;
	case token_constant_integer:
		break;
	case token_constant_decimal:
		break;
	}
}

static inline fckc_size_t gen_inc(gen_parser *parser, fckc_size_t increment)
{
	parser->cursor = parser->cursor + increment;
	return parser->cursor;
}

static void gen_parser_run(gen_parser *parser);

static inline fckc_size_t gen_include(gen_parser *parser, const gen_parse_view view)
{
	const token *header_name = view.token + 1;
	fck_assert(header_name->category == token_category_preprocessor && header_name->type == token_preprocessor_header_name);

	const source_text *source = view.source + 1;
	const gen_entry   *header = gen_database_get(parser->gendb, source_text_get(source), source->len);
	if (header)
	{
		// If not this branch... URGH, SYYYYSTEM headers
		// Ok so... we will have a symbol table
		// We can CRC the symbol table and re-use header permutations
		// That would be incredible smart, wouldn't it?
		gen_parser header_parser = {
			.gendb  = parser->gendb,
			.soa    = header->soa,
			.cursor = 0,
			.begin  = 0,
			.end    = token_soa_count(header->soa),
		};
		gen_parser_run(&header_parser);

	}

	const fckc_size_t newline = gen_find(&view, make_token(token_category_punctuator_single, token_punctuator_single_newline));
	fck_assert(newline);

	return newline;
}

static inline void gen_parse_preprocessor(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_preprocessor);

	switch (view.token->type)
	{
	default:
	case token_preprocessor_header_name:
		fck_fail;
		break;
	case token_preprocessor_define:
		break;
	case token_preprocessor_elif:
		break;
	case token_preprocessor_else:
		break;
	case token_preprocessor_endif:
		break;
	case token_preprocessor_error:
		break;
	case token_preprocessor_if:
		break;
	case token_preprocessor_ifdef:
		break;
	case token_preprocessor_ifndef:
		break;
	case token_preprocessor_include:
		gen_inc(parser, gen_include(parser, view));
		break;
	case token_preprocessor_line:
		break;
	case token_preprocessor_pragma:
		break;
	case token_preprocessor_undef:
		break;
	case token_preprocessor_elifdef:
		break;
	case token_preprocessor_elifndef:
		break;
	case token_preprocessor_hash:
		break;
	case token_preprocessor_hash_hash:
		break;
	case token_preprocessor_defined:
		break;
		break;
	case token_preprocessor_va_args:
		break;
	case token_preprocessor_embed:
		break;
	}
}

static inline void gen_parse_punctuator_single(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_punctuator_single);
	switch (view.token->type)
	{
	default:
		fck_fail;
		break;
	case token_punctuator_single_lbracket:
		break;
	case token_punctuator_single_rbracket:
		break;
	case token_punctuator_single_lparen:
		break;
	case token_punctuator_single_rparen:
		break;
	case token_punctuator_single_lbrace:
		break;
	case token_punctuator_single_rbrace:
		break;
	case token_punctuator_single_question:
		break;
	case token_punctuator_single_semicolon:
		break;
	case token_punctuator_single_colon:
		break;
	case token_punctuator_single_comma:
		break;
	case token_punctuator_single_tilde:
		break;
	case token_punctuator_single_newline:
		break;
	case token_punctuator_single_dot:
		break;
	case token_punctuator_single_plus:
		break;
	case token_punctuator_single_minus:
		break;
	case token_punctuator_single_percent:
		break;
	case token_punctuator_single_star:
		break;
	case token_punctuator_single_slash:
		break;
	case token_punctuator_single_caret:
		break;
	case token_punctuator_single_ampersand:
		break;
	case token_punctuator_single_pipe:
		break;
	case token_punctuator_single_exclaim:
		break;
	case token_punctuator_single_less:
		break;
	case token_punctuator_single_greater:
		break;
	case token_punctuator_single_equal:
		break;
	case token_punctuator_single_hash:
		break;
	}
}

static inline void gen_parse_punctuator_multi(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_punctuator_multi);
	switch (view.token->type)
	{
	default:
		fck_fail;
		break;
	case token_punctuator_multi_arrow:
		break;
	case token_punctuator_multi_minus_minus:
		break;
	case token_punctuator_multi_plus_plus:
		break;
	case token_punctuator_multi_less_less:
		break;
	case token_punctuator_multi_greater_greater:
		break;
	case token_punctuator_multi_less_equal:
		break;
	case token_punctuator_multi_greater_equal:
		break;
	case token_punctuator_multi_equal_equal:
		break;
	case token_punctuator_multi_exclaim_equal:
		break;
	case token_punctuator_multi_ampersand_ampersand:
		break;
	case token_punctuator_multi_pipe_pipe:
		break;
	case token_punctuator_multi_ellipsis:
		break;
	case token_punctuator_multi_plus_equal:
		break;
	case token_punctuator_multi_minus_equal:
		break;
	case token_punctuator_multi_star_equal:
		break;
	case token_punctuator_multi_slash_equal:
		break;
	case token_punctuator_multi_percent_equal:
		break;
	case token_punctuator_multi_less_less_equal:
		break;
	case token_punctuator_multi_greater_greater_equal:
		break;
	case token_punctuator_multi_ampersand_equal:
		break;
	case token_punctuator_multi_pipe_equal:
		break;
	case token_punctuator_multi_caret_equal:
		break;
	case token_punctuator_multi_hash_hash:
		break;
	case token_punctuator_multi_digraph_lbracket:
		break;
	case token_punctuator_multi_digraph_rbracket:
		break;
	case token_punctuator_multi_digraph_lbrace:
		break;
	case token_punctuator_multi_digraph_rbrace:
		break;
	case token_punctuator_multi_digraph_hash:
		break;
	case token_punctuator_multi_digraph_hash_hash:
		break;
	}
}

static void gen_parser_run(gen_parser *parser)
{
	const source_text *source;
	const token       *tokens;
	const fckc_size_t  count = token_soa_split_const(parser->soa, &source, &tokens);
	fck_assert(count <= parser->end);

	gen_parser_for(parser)
	{
		const token *token = tokens + parser->cursor;

		fck_assert(token->category != token_category_invalid);
		switch (token->category)
		{
		case token_category_common:
			gen_parse_common(parser);
			break;
		case token_category_keyword_standard:
			gen_parse_keyword_standard(parser);
			break;
		case token_category_keyword_extended:
			gen_parse_keyword_extended(parser);
			break;
		case token_category_constant:
			gen_parse_constant(parser);
			break;
		case token_category_preprocessor:
			gen_parse_preprocessor(parser);
			break;
		case token_category_punctuator_single:
			gen_parse_punctuator_single(parser);
			break;
		case token_category_punctuator_multi:
			gen_parse_punctuator_multi(parser);
			break;
		case token_category_invalid:
			fck_fail;
			break;
		}
	}
}

int gen_parse(struct gen_database *gendb, const struct gen_entry *entry)
{
	// xtoken *tokens;

	// const struct token_soa *tokens = gen_tokensize(persistent, temp, source, len);

	gen_parser parser = {
		.gendb  = gendb,
		.soa    = entry->soa,
		.cursor = 0,
		.begin  = 0,
		.end    = token_soa_count(entry->soa),
	};

	gen_parser_run(&parser);
	return 0;
}