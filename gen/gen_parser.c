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

#include <fck_hash.h>

#include <fckc_math.h>

#include <limits.h>

typedef struct gen_pp_eval_stack
{
	// Is 64 down enough? UUUH
	fckc_u64 taken;
	fckc_u64 depth;
} gen_pp_eval_stack;

typedef struct gen_parse_view
{
	const source_text *source;
	const token       *token;
	fckc_size_t        relative;
	fckc_size_t        count;
} gen_parse_view;

typedef struct gen_pp_parameter
{
	source_text source;
	token       token;
} gen_pp_parameter;

typedef struct gen_pp_define
{
	source_text identifier;

	/* set */ gen_pp_parameter *parameters;
	gen_parse_view              replacement;
} gen_pp_define;

typedef struct gen_parser
{
	gen_database *gendb;

	const struct token_soa *soa;

	fckc_size_t cursor;
	fckc_size_t begin;
	fckc_size_t end;

	struct token_soa *result;

	// Maybe a pp struct
	/* set */ gen_pp_define *defines;

	gen_pp_eval_stack evals;
} gen_parser;

typedef enum gen_pp_op_type
{
	gen_pp_op_ternary,       // 1
	gen_pp_op_logical_or,    // 2
	gen_pp_op_logical_and,   // 3
	gen_pp_op_bitwise_or,    // 4
	gen_pp_op_bitwise_xor,   // 5
	gen_pp_op_bitwise_and,   // 6
	gen_pp_op_equal,         // 7
	gen_pp_op_not_equal,     // 7
	gen_pp_op_less,          // 8
	gen_pp_op_greater,       // 8
	gen_pp_op_less_equal,    // 8
	gen_pp_op_greater_equal, // 8
	gen_pp_op_shift_left,    // 9
	gen_pp_op_shift_right,   // 9
	gen_pp_op_add,           // 10
	gen_pp_op_subtract,      // 10
	gen_pp_op_multiply,      // 11
	gen_pp_op_divide,        // 11
	gen_pp_op_modulus,       // 11

	gen_pp_op_constant,
	gen_pp_op_parsing_error,
} gen_pp_op_type;

typedef struct gen_pp_op
{
	source_text    raw;
	gen_pp_op_type type;
	// What a long ugly name
	int            is_unsigned;
	union {
		intmax_t  i64;
		uintmax_t u64;
	} value;
} gen_pp_op;

#define gen_parser_for(parser) for ((parser)->cursor = (parser)->begin; (parser)->cursor < (parser)->end; (parser)->cursor++)

static unsigned int gen_hex_digit(char x)
{
	if (x >= '0' && x <= '9')
	{
		return (unsigned int)(x - '0');
	}

	if (x >= 'A' && x <= 'F')
	{
		return (unsigned int)(x - 'A') + 10u;
	}

	if (x >= 'a' && x <= 'f')
	{
		return (unsigned int)(x - 'a') + 10u;
	}

	// suffixes! We just discard
	return UINT_MAX;
}

static inline unsigned long long gen_pp_parse_integer(const char *text, fckc_size_t len, unsigned long long base, fckc_size_t *offset)
{
	// TODO: handle signed and unsigned correctly with LONG_LONG_MAX checks
	// decimals -> only if suffixed with u
	// oct, hex, etc -> x < LONG_LONG_MAX -> signed else unsigned

	unsigned long long value = 0;

	fckc_size_t index = 0;
	for (; index < len; index++)
	{
		const char    *character = text + index;
		const unsigned digit     = gen_hex_digit(*character);
		if (digit >= base)
		{
			break;
		}

		if (value <= (ULONG_LONG_MAX - digit) / base)
		{
			value = value * base + digit;
		}
		else
		{
			value = ULONG_LONG_MAX;
		}
	}
	if (offset)
	{
		*offset = index;
	}
	return value;
}

static inline gen_pp_op gen_pp_op_parse_from_char_literal(const source_text *raw)
{
	fck_assert(raw->len != 0);

	// I think raw text DOES NOT contain the quotation marks...
	const char *text = source_text_get(raw);

	fckc_u64 sum = 0;
	for (fckc_size_t index = 0; index < raw->len; index++)
	{
		const fckc_size_t remaining = raw->len - index;

		fckc_u64 value = 0;
		if (text[index] == '\\' && remaining >= 2)
		{
			// We just skip over the escaped char
			index = index + 1;

			fckc_u64 offset = 1; // Speculation for all cases but octal and hex
			switch (text[index])
			{
			// Escaped and defaulted... well, you can escape a lot
			default  : value = text[index]; break;
			case '\\': value = to_u64('\\'); break;
			case '\'': value = to_u64('\''); break;
			case '"' : value = to_u64('\"'); break;
			case '?' : value = to_u64('\?'); break;
			case 'a' : value = to_u64('\a'); break;
			case 'b' : value = to_u64('\b'); break;
			case 't' : value = to_u64('\t'); break;
			case 'f' : value = to_u64('\f'); break;
			case 'n' : value = to_u64('\n'); break;
			case 'r' : value = to_u64('\r'); break;
			case 'v' : value = to_u64('\v'); break;
			case 'x': // Munch of this is ALL VALID text
			case 'X':
				// skip over x/X
				index = index + 1;
				value = to_u64(gen_pp_parse_integer(text + index, remaining - 2, 16, &offset));
				break;
			case '0':
			case '1':
			case '2':
			case '3':
			case '4':
			case '5':
			case '6':
			case '7':
				// Munch of this one is only up to three!
				value = to_u64(gen_pp_parse_integer(text + index, fck_min(remaining - 1, 3), 8, &offset));
				break;
			}

			if (offset)
			{
				index = index + offset - 1;
			}
		}
		else
		{
			value = text[index];
		}

		sum = (sum << 8) | (value & 0xFF);
	}

	const gen_pp_op result = {
		.raw         = *raw,
		.type        = gen_pp_op_constant,
		.is_unsigned = 1,
		.value.u64   = sum,
	};
	return result;
}

static inline gen_pp_op gen_pp_op_create_parsing_error(const source_text *raw)
{
	const gen_pp_op result = {
		.raw  = *raw,
		.type = gen_pp_op_parsing_error,
	};
	return result;
}

static inline gen_pp_op gen_pp_op_parse_from_integer(const source_text *raw)
{
	const char *text = source_text_get(raw);

	fckc_u64           offset = 0;
	unsigned long long base   = 10;
	if (text[0] == '0' && raw->len >= 2)
	{
		switch (text[1])
		{
		case 'b':
			offset = 2;
			base   = 2;
			break;
		case '0':
		case '1':
		case '2':
		case '3':
		case '4':
		case '5':
		case '6':
		case '7':
			offset = 1;
			base   = 8;
			break;
		case 'x':
		case 'X':
			offset = 2;
			base   = 16;
			break;
		}
	}

	const fckc_u64  value  = to_u64(gen_pp_parse_integer(text + offset, raw->len - offset, base, NULL));
	const gen_pp_op result = {
		.raw         = *raw,
		.type        = gen_pp_op_constant,
		.is_unsigned = 1, // unary can flip this
		.value.u64   = value,
	};
	return result;
}

static inline int gen_pp_op_precedence(gen_pp_op_type op)
{
	switch (op)
	{
	case gen_pp_op_ternary      : return 1;
	case gen_pp_op_logical_or   : return 2;
	case gen_pp_op_logical_and  : return 3;
	case gen_pp_op_bitwise_or   : return 4;
	case gen_pp_op_bitwise_xor  : return 5;
	case gen_pp_op_bitwise_and  : return 6;
	case gen_pp_op_equal        :
	case gen_pp_op_not_equal    : return 7;
	case gen_pp_op_less         :
	case gen_pp_op_greater      :
	case gen_pp_op_less_equal   :
	case gen_pp_op_greater_equal: return 8;
	case gen_pp_op_shift_left   :
	case gen_pp_op_shift_right  : return 9;
	case gen_pp_op_add          :
	case gen_pp_op_subtract     : return 10;
	case gen_pp_op_multiply     :
	case gen_pp_op_divide       :
	case gen_pp_op_modulus      : return 11;
	default                     : return -1;
	}
}

static int gen_pp_eval_stack_push(gen_pp_eval_stack *stack, fckc_size_t condition)
{
	const int current = to_int(stack->depth);
	fck_assert(current < sizeof(stack->taken) * 8);
	stack->taken = (stack->taken & ~(1ULL << current)) | ((!!to_int(condition)) << current);
	stack->depth = current + 1;
	return !!to_int(condition);
}

static int gen_pp_eval_stack_peek(gen_pp_eval_stack *stack)
{
	if (stack->depth == 0LLU)
	{
		return 0;
	}
	const int current = to_int(stack->depth) - 1;
	return (stack->taken >> current) & 1ULL;
}

static void gen_pp_eval_stack_pop(gen_pp_eval_stack *stack)
{
	const int current = to_int(stack->depth);
	stack->depth      = current - 1;
}

static fckc_u64 source_text_hash(const source_text *text)
{
	return fck_hash(source_text_get(text), text->len);
}

static fckc_u64 gen_pp_define_probe_hash(const source_text *text)
{
	const fckc_u64 id = source_text_hash(text);

	const fckc_u64 hash = id;
	return hash;
}

static fckc_u64 gen_pp_define_hash(const gen_pp_define *def)
{
	const fckc_u64 hash = gen_pp_define_probe_hash(&def->identifier);
	return hash;
}

static inline void gen_parser_commit_view(gen_parser *parser, gen_parse_view *view)
{
	// Yeah, nothing will go wrong here lol
	parser->cursor = parser->cursor + view->relative;
	fck_assert(parser->cursor <= parser->end);
	view->relative = 0;
}

static inline fckc_size_t gen_view_count(const gen_parse_view *view)
{
	return view->count;
}

static inline gen_parse_view gen_view_advance(const gen_parse_view *view, fckc_size_t increment)
{
	if (increment > view->count)
	{
		return (gen_parse_view){0};
	}

	const gen_parse_view result = {
		.source   = view->source + increment,
		.token    = view->token + increment,
		.relative = view->relative + increment,
		.count    = view->count - increment,
	};

	return result;
}

static inline gen_parse_view gen_view_slice(const gen_parse_view *view, fckc_size_t begin, fckc_size_t end)
{
	fck_assert(end <= view->count);
	fck_assert(begin <= view->count);

	const fckc_size_t count = to_size_t(end - begin);

	const gen_parse_view result = {
		.source   = view->source + begin,
		.token    = view->token + begin,
		.relative = view->relative + begin,
		.count    = count,
	};

	return result;
}

static inline fckc_size_t gen_view_next(gen_parse_view *view)
{
	*view = gen_view_advance(view, 1);

	const fckc_size_t count = gen_view_count(view);
	return count;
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
		.source   = source + parser->cursor,
		.token    = tokens + parser->cursor,
		.relative = 0,
		.count    = count - parser->cursor,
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
	fck_static_assert(sizeof(tok) == sizeof(needle), "Size is not matching");
	memcpy(&needle, &tok, sizeof(tok));

	const fckc_size_t step = sizeof(fckc_i128) / sizeof(token);

	// TODO: Throughput might be better if we go with two chunks rather than 1
	fckc_size_t index = 0;
	for (; index < simd; index = index + step)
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
		// If we do not want to hit SIMD fallback, we can also adjust u64 path to handle N >= 16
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
	default                             : fck_fail; break;
	case token_keyword_standard_auto    : break;
	case token_keyword_standard_break   : break;
	case token_keyword_standard_case    : break;
	case token_keyword_standard_char    : break;
	case token_keyword_standard_const   : break;
	case token_keyword_standard_continue: break;
	case token_keyword_standard_default : break;
	case token_keyword_standard_do      : break;
	case token_keyword_standard_double  : break;
	case token_keyword_standard_else    : break;
	case token_keyword_standard_enum    : break;
	case token_keyword_standard_extern  : break;
	case token_keyword_standard_float   : break;
	case token_keyword_standard_for     : break;
	case token_keyword_standard_goto    : break;
	case token_keyword_standard_if      : break;
	case token_keyword_standard_int     : break;
	case token_keyword_standard_long    : break;
	case token_keyword_standard_register: break;
	case token_keyword_standard_return  : break;
	case token_keyword_standard_short   : break;
	case token_keyword_standard_signed  : break;
	case token_keyword_standard_sizeof  : break;
	case token_keyword_standard_static  : break;
	case token_keyword_standard_struct  : break;
	case token_keyword_standard_switch  : break;
	case token_keyword_standard_typedef : break;
	case token_keyword_standard_union   : break;
	case token_keyword_standard_unsigned: break;
	case token_keyword_standard_void    : break;
	case token_keyword_standard_volatile: break;
	case token_keyword_standard_while   : break;
	}
}

static inline void gen_parse_keyword_extended(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_keyword_extended);
	switch (view.token->type)
	{
	default                                  : fck_fail; break;
	case token_keyword_extended_inline       : break;
	case token_keyword_extended_restrict     : break;
	case token_keyword_extended_Alignas      : break;
	case token_keyword_extended_Alignof      : break;
	case token_keyword_extended_Atomic       : break;
	case token_keyword_extended_Bool         : break;
	case token_keyword_extended_Complex      : break;
	case token_keyword_extended_Generic      : break;
	case token_keyword_extended_Imaginary    : break;
	case token_keyword_extended_Noreturn     : break;
	case token_keyword_extended_Thread_local : break;
	case token_keyword_extended_Static_assert: break;
	}
}

static inline void gen_parse_constant(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_constant);
	switch (view.token->type)
	{
	default                    : fck_fail; break;
	case token_constant_string : break;
	case token_constant_char   : break;
	case token_constant_integer: break;
	case token_constant_decimal: break;
	}
}

static inline fckc_size_t gen_inc(gen_parser *parser, fckc_size_t increment)
{
	fck_assert(parser->cursor < parser->end);

	parser->cursor = parser->cursor + increment;
	return parser->cursor;
}

static inline fckc_size_t gen_dec(gen_parser *parser, fckc_size_t decrement)
{
	fck_assert(parser->cursor > parser->begin);

	parser->cursor = parser->cursor - decrement;
	return parser->cursor;
}

static inline fckc_size_t gen_newline(const gen_parse_view *view)
{
	const fckc_size_t newline = gen_find(view, make_token(token_category_punctuator_single, token_punctuator_single_newline));
	fck_assert(newline);
	return newline - 1;
}

static inline gen_parse_view gen_define_parameter_list(kll_allocator *allocator, gen_parse_view it, gen_pp_parameter **output)
{
	if (token_is_not(*it.token, token_category_punctuator_single, token_punctuator_single_lparen))
	{
		return it;
	}

	// 2,	3,		5,			7
	// 0,	1,		2,			3
	// ()	(...)	(x, y)		(x, y, z)
	// There is a mathematical formula for this!
	// (x - 1) / 2
	const fckc_size_t result = gen_find(&it, make_token(token_category_punctuator_single, token_punctuator_single_rparen));
	if (result)
	{
		const fckc_size_t at = result - 1;

		gen_parse_view lit = gen_view_slice(&it, 0, at);

		const fckc_size_t count = at / 2;

		// Why "* 2", David? Well, you see, I assume a worst case growth factor of 0.5
		*output = fck_set_new(gen_pp_parameter, allocator, count * 2);
		while (gen_view_next(&lit))
		{
			if (token_is(*lit.token, token_category_common, token_common_identifier))
			{
				const fckc_u64         hash      = source_text_hash(lit.source);
				const gen_pp_parameter parameter = {.source = *lit.source, .token = *lit.token};
				fck_set_add(*output, hash, parameter);
				continue;
			}

			if (token_is(*lit.token, token_category_punctuator_multi, token_punctuator_multi_ellipsis))
			{
				const source_text source = source_text_from_literal("__VA_ARGS__");
				const token       tok    = make_token(token_category_preprocessor, token_preprocessor_va_args);

				const fckc_u64         hash      = source_text_hash(&source);
				const gen_pp_parameter parameter = {.source = source, .token = tok};
				fck_set_add(*output, hash, parameter);
				continue;
			}
		}
	}
	it = gen_view_advance(&it, result);
	return it;
}

static inline fckc_size_t gen_is_defined(gen_parser *parser, gen_parse_view *it)
{
	gen_view_next(it);

	fck_assert(token_is(*it->token, token_category_common, token_common_identifier));
	const source_text identifier = *it->source;

	const fckc_u64 hash = gen_pp_define_probe_hash(&identifier);

	const fckc_size_t result = fck_set_find(parser->defines, hash);

	*it = gen_view_advance(it, gen_newline(it));
	fck_assert(token_is(*it->token, token_category_punctuator_single, token_punctuator_single_newline));

	gen_parser_commit_view(parser, it);
	return result;
}

static inline fckc_i128 gen_pp_simd_mask(token_preprocessor_type type)
{
	const token tok = make_token(token_category_preprocessor, type);

	fckc_u8 value;
	memcpy(&value, &tok, sizeof(tok));

	const fckc_i128 mask = fck_simd_i128_set1_i8(value);
	return mask;
}

static inline void gen_maybe_repeat_pp_branch(gen_parser *parser, gen_parse_view it)
{
	if (it.token->category == token_category_preprocessor)
	{
		switch (it.token->type)
		{
		default                         : break;
		case token_preprocessor_elif    :
		case token_preprocessor_elifdef :
		case token_preprocessor_elifndef: gen_dec(parser, 1); break;
		}
	}
}

static inline gen_pp_op gen_pp_constant_evaluate_unary(gen_pp_op op, token_punctuator_single_type type)
{
	if (op.type != gen_pp_op_constant)
	{
		return gen_pp_op_create_parsing_error(&op.raw);
	}

	switch (type)
	{
	default: return gen_pp_op_create_parsing_error(&op.raw);
	case token_punctuator_single_minus:
		if (op.is_unsigned)
		{
			op.value.i64   = -op.value.u64;
			op.is_unsigned = 1;
		}
		else
		{
			op.value.i64 = -op.value.i64;
		}
		return op;
	case token_punctuator_single_tilde:
		if (op.is_unsigned)
		{
			op.value.u64 = ~op.value.u64;
		}
		else
		{
			op.value.i64 = ~op.value.i64;
		}
		return op;
	case token_punctuator_single_exclaim:
		if (op.is_unsigned)
		{
			op.value.u64 = !op.value.u64;
		}
		else
		{
			op.value.i64 = !op.value.i64;
		}
		return op;
	}
}

static inline gen_pp_op gen_pp_constant_prefix(gen_parser *parser, gen_parse_view it)
{
	if (token_of(*it.token, token_category_constant))
	{
		if (it.token->type == token_constant_integer)
		{
			return gen_pp_op_parse_from_integer(it.source);
		}
		if (it.token->type == token_constant_char)
		{
			return gen_pp_op_parse_from_char_literal(it.source);
		}
		return gen_pp_op_create_parsing_error(it.source);
	}

	if (token_of(*it.token, token_category_punctuator_single))
	{
		switch (it.token->type)
		{
		default: return gen_pp_op_create_parsing_error(it.source);
		case token_punctuator_single_plus:
			// Adds a '+' at the front of a number and feels big. It does not do anything besides being absolutely useless
			// We can treat it as nothing in unary land
			return gen_pp_constant_prefix(parser, gen_view_advance(&it, 1));
		case token_punctuator_single_minus:
		case token_punctuator_single_tilde:
		case token_punctuator_single_exclaim:
			// I hate people and I hate debugability #cpp
			return gen_pp_constant_evaluate_unary(gen_pp_constant_prefix(parser, gen_view_advance(&it, 1)), it.token->type);
		case token_punctuator_single_lparen: /*TODO */ break;
		}
	}
	return gen_pp_op_create_parsing_error(it.source);
}

void gen_pp_constant_evaluate(gen_parser *parser, gen_parse_view it)
{
	for (fckc_size_t index = 0; index < it.count; index++)
	{
	}
}

static inline gen_parse_view gen_pp_constant_expression(gen_parser *parser, gen_parse_view it)
{
	gen_view_next(&it);
	fck_assert(token_is(*it.token, token_category_common, token_common_identifier));

	return it;
}

static inline gen_parse_view gen_skip_pp_block(gen_parser *parser, gen_parse_view it)
{
	const fckc_size_t step  = sizeof(fckc_i128) / sizeof(token);
	const fckc_size_t slack = it.count % step;
	const fckc_size_t simd  = it.count - slack;

	// WE ENTER when we know we are at 1!
	int depth = 0;

	const fckc_i128 mif     = gen_pp_simd_mask(token_preprocessor_if);
	const fckc_i128 mifdef  = gen_pp_simd_mask(token_preprocessor_ifdef);
	const fckc_i128 mifndef = gen_pp_simd_mask(token_preprocessor_ifndef);

	const fckc_i128 melif     = gen_pp_simd_mask(token_preprocessor_elif);
	const fckc_i128 melifdef  = gen_pp_simd_mask(token_preprocessor_elifdef);
	const fckc_i128 melifndef = gen_pp_simd_mask(token_preprocessor_elifndef);
	const fckc_i128 melse     = gen_pp_simd_mask(token_preprocessor_else);

	const fckc_i128 mendif = gen_pp_simd_mask(token_preprocessor_endif);

	for (fckc_size_t index = 0; index < simd; index = index + step)
	{
		const token    *current = it.token + index;
		const fckc_i128 tokens  = fck_simd_i128_loadu(current);

		fckc_i128 inc = fck_simd_i128_cmpeq_i8(tokens, mif);
		inc           = fck_simd_i128_or(inc, fck_simd_i128_cmpeq_i8(tokens, mifdef));
		inc           = fck_simd_i128_or(inc, fck_simd_i128_cmpeq_i8(tokens, mifndef));

		fckc_i128 branch = fck_simd_i128_cmpeq_i8(tokens, melif);
		branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, melifdef));
		branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, melifndef));
		branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, melse));

		const fckc_i128 dec = fck_simd_i128_cmpeq_i8(tokens, mendif);

		const fckc_i128 any = fck_simd_i128_or(fck_simd_i128_or(inc, dec), branch);

		const fckc_u16 increments = to_u16(fck_simd_i128_movemask_i8(inc));
		const fckc_u16 decrements = to_u16(fck_simd_i128_movemask_i8(dec));
		const fckc_u16 branches   = to_u16(fck_simd_i128_movemask_i8(branch));

		fckc_u16 terminates = to_u16(fck_simd_i128_movemask_i8(fck_simd_i128_or(dec, branch)));
		while (terminates)
		{
			const int      at          = fck_lszcnt_u32(terminates);
			const fckc_u16 smear       = to_u16((1u << at) - 1u);
			const int      speculation = depth + fck_popcnt_u32(increments & smear) - fck_popcnt_u32(decrements & smear);

			if (speculation == 0)
			{
				it = gen_view_advance(&it, index + at);
				gen_parser_commit_view(parser, &it);
				return it;
			}

			terminates = terminates & (terminates - 1u);
		}
		depth = depth + fck_popcnt_u32(increments) - fck_popcnt_u32(decrements);
	}

	it = gen_view_advance(&it, simd - 1);
	while (gen_view_next(&it))
	{
		if (it.token->category == token_category_preprocessor)
		{
			switch (it.token->type)
			{
			default                       : break;
			case token_preprocessor_if    :
			case token_preprocessor_ifdef :
			case token_preprocessor_ifndef: depth = depth + 1; break;

			case token_preprocessor_elif:
			case token_preprocessor_elifdef:
			case token_preprocessor_elifndef:
			case token_preprocessor_else:
				if (depth == 0)
				{
					// We are back on the same level - Time to go into the other branches! :)
					gen_parser_commit_view(parser, &it);
					return it;
				}
				break;

			case token_preprocessor_endif:
				depth = depth - 1;
				if (depth < 0)
				{
					// We literally broke out into negative space!
					gen_parser_commit_view(parser, &it);
					return it;
				}
				break;
			}
		}
	}

	return it;
}

static inline gen_parse_view gen_undef(gen_parser *parser, gen_parse_view it)
{
	fck_assert(token_is(*it.token, token_category_preprocessor, token_preprocessor_undef));
	gen_view_next(&it);

	fck_assert(token_is(*it.token, token_category_common, token_common_identifier));
	const source_text identifier = *it.source;

	const fckc_u64 hash = gen_pp_define_probe_hash(&identifier);
	fck_set_remove(parser->defines, hash);

	it = gen_view_advance(&it, gen_newline(&it));
	fck_assert(token_is(*it.token, token_category_punctuator_single, token_punctuator_single_newline));

	gen_parser_commit_view(parser, &it);
	return it;
}

static inline gen_parse_view gen_define(gen_parser *parser, gen_parse_view it)
{
	fck_assert(token_is(*it.token, token_category_preprocessor, token_preprocessor_define));
	gen_view_next(&it);

	fck_assert(token_is(*it.token, token_category_common, token_common_identifier));
	const source_text identifier = *it.source;
	gen_view_next(&it);

	gen_pp_parameter *parameters = NULL;

	kll_allocator *allocator = kll_as_allocator(parser->gendb->lifetime);

	it = gen_define_parameter_list(allocator, it, &parameters);

	const fckc_size_t    newline     = gen_newline(&it);
	const gen_parse_view replacement = gen_view_slice(&it, 0, newline);

	// [it, newline] should be the "definition" of that define
	const gen_pp_define define = {
		.identifier  = identifier,
		.parameters  = parameters,
		.replacement = replacement,
	};

	const fckc_u64 hash = gen_pp_define_hash(&define);
	fck_set_add(parser->defines, hash, define);

	it = gen_view_advance(&it, newline);
	gen_parser_commit_view(parser, &it);
	return it;
}

static void gen_parser_run(gen_parser *parser);

static inline gen_parse_view gen_include(gen_parser *parser, gen_parse_view it)
{
	fck_assert(token_is(*it.token, token_category_preprocessor, token_preprocessor_include));
	gen_view_next(&it);

	fck_assert(token_is(*it.token, token_category_preprocessor, token_preprocessor_header_name));

	const source_text *source = it.source;
	const gen_entry   *header = gen_database_get(parser->gendb, source_text_get(source), source->len);
	if (header)
	{
		// If not this branch... URGH, SYYYYSTEM headers
		// Ok so... we will have a symbol table
		// We can CRC the symbol table and re-use header permutations
		// That would be incredible smart, wouldn't it?
		gen_parser header_parser = {
			.gendb   = parser->gendb,
			.soa     = header->soa,
			.cursor  = 0,
			.begin   = 0,
			.defines = parser->defines, // I think we should maintain our own...
			.end     = token_soa_count(header->soa),
		};
		gen_parser_run(&header_parser);
	}

	it = gen_view_advance(&it, gen_newline(&it));
	gen_parser_commit_view(parser, &it);
	return it;
}

static inline void gen_parse_preprocessor(gen_parser *parser)
{
	// NOTE: Most, if not all, directives END on newline!!
	gen_parse_view view = gen_view(parser, token_category_preprocessor);

	switch (view.token->type)
	{
	default:
	case token_preprocessor_hash:        /* define */
	case token_preprocessor_hash_hash:   /* define */
	case token_preprocessor_va_args:     /* define */
	case token_preprocessor_header_name: /* include */
		/* These are complimentary */
		fck_fail;
		break;
	case token_preprocessor_defined:
	case token_preprocessor_embed:
	case token_preprocessor_error:
	case token_preprocessor_line:
	case token_preprocessor_pragma:
		/* Not implemented yet */
		fck_fail;
		break;
	case token_preprocessor_define: gen_define(parser, view); break;
	case token_preprocessor_undef : gen_undef(parser, view); break;
	case token_preprocessor_elif:
		if (gen_pp_eval_stack_peek(&parser->evals))
		{
			gen_skip_pp_block(parser, view);
			break;
		}
		/* FALL THROUGH!!! */
		/* ~~~~~~~~~~^~!!! */
	case token_preprocessor_if:
		// TODO
		break;
	case token_preprocessor_elifdef:
		if (gen_pp_eval_stack_peek(&parser->evals))
		{
			gen_skip_pp_block(parser, view);
			break;
		}
		/* FALL THROUGH!!! */
		/* ~~~~~~~^~~~~!!! */
	case token_preprocessor_ifdef:
		if (!gen_pp_eval_stack_push(&parser->evals, gen_is_defined(parser, &view)))
		{
			gen_maybe_repeat_pp_branch(parser, gen_skip_pp_block(parser, view));
		}
		break;
	case token_preprocessor_elifndef:
		if (gen_pp_eval_stack_peek(&parser->evals))
		{
			gen_skip_pp_block(parser, view);
			break;
		}
		/* FALL THROUGH!!! */
		/* ~~~^~~~~~~~~!!! */
	case token_preprocessor_ifndef:
		if (gen_pp_eval_stack_push(&parser->evals, gen_is_defined(parser, &view)))
		{
			gen_maybe_repeat_pp_branch(parser, gen_skip_pp_block(parser, view));
		}
		break;
	case token_preprocessor_else:
		if (gen_pp_eval_stack_peek(&parser->evals))
		{
			gen_skip_pp_block(parser, view);
			break;
		}
		break;
	case token_preprocessor_endif  : gen_pp_eval_stack_pop(&parser->evals); break;
	case token_preprocessor_include: gen_include(parser, view); break;
	}
}

static inline void gen_parse_punctuator_single(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_punctuator_single);
	switch (view.token->type)
	{
	default                               : fck_fail; break;
	case token_punctuator_single_lbracket : break;
	case token_punctuator_single_rbracket : break;
	case token_punctuator_single_lparen   : break;
	case token_punctuator_single_rparen   : break;
	case token_punctuator_single_lbrace   : break;
	case token_punctuator_single_rbrace   : break;
	case token_punctuator_single_question : break;
	case token_punctuator_single_semicolon: break;
	case token_punctuator_single_colon    : break;
	case token_punctuator_single_comma    : break;
	case token_punctuator_single_tilde    : break;
	case token_punctuator_single_newline  : break;
	case token_punctuator_single_dot      : break;
	case token_punctuator_single_plus     : break;
	case token_punctuator_single_minus    : break;
	case token_punctuator_single_percent  : break;
	case token_punctuator_single_star     : break;
	case token_punctuator_single_slash    : break;
	case token_punctuator_single_caret    : break;
	case token_punctuator_single_ampersand: break;
	case token_punctuator_single_pipe     : break;
	case token_punctuator_single_exclaim  : break;
	case token_punctuator_single_less     : break;
	case token_punctuator_single_greater  : break;
	case token_punctuator_single_equal    : break;
	case token_punctuator_single_hash     : break;
	}
}

static inline void gen_parse_punctuator_multi(gen_parser *parser)
{
	const gen_parse_view view = gen_view(parser, token_category_punctuator_multi);
	switch (view.token->type)
	{
	default                                          : fck_fail; break;
	case token_punctuator_multi_arrow                : break;
	case token_punctuator_multi_minus_minus          : break;
	case token_punctuator_multi_plus_plus            : break;
	case token_punctuator_multi_less_less            : break;
	case token_punctuator_multi_greater_greater      : break;
	case token_punctuator_multi_less_equal           : break;
	case token_punctuator_multi_greater_equal        : break;
	case token_punctuator_multi_equal_equal          : break;
	case token_punctuator_multi_exclaim_equal        : break;
	case token_punctuator_multi_ampersand_ampersand  : break;
	case token_punctuator_multi_pipe_pipe            : break;
	case token_punctuator_multi_ellipsis             : break;
	case token_punctuator_multi_plus_equal           : break;
	case token_punctuator_multi_minus_equal          : break;
	case token_punctuator_multi_star_equal           : break;
	case token_punctuator_multi_slash_equal          : break;
	case token_punctuator_multi_percent_equal        : break;
	case token_punctuator_multi_less_less_equal      : break;
	case token_punctuator_multi_greater_greater_equal: break;
	case token_punctuator_multi_ampersand_equal      : break;
	case token_punctuator_multi_pipe_equal           : break;
	case token_punctuator_multi_caret_equal          : break;
	case token_punctuator_multi_hash_hash            : break;
	case token_punctuator_multi_digraph_lbracket     : break;
	case token_punctuator_multi_digraph_rbracket     : break;
	case token_punctuator_multi_digraph_lbrace       : break;
	case token_punctuator_multi_digraph_rbrace       : break;
	case token_punctuator_multi_digraph_hash         : break;
	case token_punctuator_multi_digraph_hash_hash    : break;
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
		case token_category_common           : gen_parse_common(parser); break;
		case token_category_keyword_standard : gen_parse_keyword_standard(parser); break;
		case token_category_keyword_extended : gen_parse_keyword_extended(parser); break;
		case token_category_constant         : gen_parse_constant(parser); break;
		case token_category_preprocessor     : gen_parse_preprocessor(parser); break;
		case token_category_punctuator_single: gen_parse_punctuator_single(parser); break;
		case token_category_punctuator_multi : gen_parse_punctuator_multi(parser); break;
		case token_category_invalid          : fck_fail; break;
		}
	}
}

int gen_parse(struct gen_database *gendb, const struct gen_entry *entry)
{
	gen_parser parser = {
		.gendb   = gendb,
		.soa     = entry->soa,
		.cursor  = 0,
		.begin   = 0,
		.defines = fck_set_new(gen_pp_define, gendb->allocator, 512),
		.end     = token_soa_count(entry->soa),
	};

	gen_parser_run(&parser);
	return 0;
}