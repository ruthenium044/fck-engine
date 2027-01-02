#include "gen_parser.h"

#include <fckc_assert.h>

#include "gen_database.h"
#include "gen_tokeniser.h"

#include <kll.h>
#include <kll_malloc.h>

#include <fck_set.h>

#include <fck_dynarr.h>

#include <fck_os.h>

#include <fckc_simd.h>

#include <fckc_bits.h>

#include <fck_hash.h>

#include <fckc_math.h>

#include <limits.h>

#include <stdio.h>

#define gen_pp_define_v2_hash_unused    0x0
#define gen_pp_define_v2_hash_tombstone 0x1

// TODO: FIx up the eval_mode for more code paths since it got forgotten during macro expansion addition! :)
// TODO: Add diagonistic at the correct entry pointrs
// TODO: Source text having hint to file would be cool
// TODO: We are NOT handling indirect recursive macro expansion yet - Overflow crash..
typedef enum gen_parse_diagnostic_type
{
	gen_parse_diagnostic_ok = 0,
	gen_parse_diagnostic_incompatible,
	gen_parse_diagnostic_goto_next_failed,
	gen_parse_diagnostic_peek_next_failed,

	gen_parse_diagnostic_nonsense,
	gen_parse_diagnostic_out_of_tokens,
} gen_parse_diagnostic_type;

typedef enum gen_parse_result
{
	gen_parse_false,
	gen_parse_true,
	gen_parse_error,
} gen_parse_result;

typedef enum gen_parse_flow_type
{
	gen_parse_flow_break,
	gen_parse_flow_continue,
} gen_parse_flow_type;

typedef enum gen_eval_mode
{
	gen_eval_discard,
	gen_eval_compute,
} gen_eval_mode;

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

	gen_pp_op_signed_constant,
	gen_pp_op_unsigned_constant,
	gen_pp_op_parsing_error,
	gen_pp_op_parsing_discarded,
} gen_pp_op_type;

typedef struct gen_pp_op
{
	source_text raw;
	// What a long ugly name
	union {
		intmax_t  i64;
		uintmax_t u64;
	} value;
	gen_pp_op_type type;
	// TODO: if type == error -> reason; maybe even for discarded
} gen_pp_op;

typedef struct gen_pp_eval_stack
{
	// Is 64 down enough? UUUH
	fckc_u64 taken;
	fckc_u64 depth;
} gen_pp_eval_stack;

typedef struct gen_pp_parameter
{
	source_text source;
	token       token;
} gen_pp_parameter;

typedef struct gen_token_segment
{
	source_text identifier;

	fckc_size_t        count;
	const token       *tokens;
	const source_text *source;

	struct gen_token_segment *next;
} gen_token_segment;

// This stream reallt is a bit of a nightmare
// One file, top to bottom, easy
// Macro? We need to do that shit first
// Include? Same shit, evaluate first
// So it seems like we need to squeeze all that shit in
typedef struct gen_token_stream_v2
{
	kll_allocator     *allocator;
	gen_token_segment *first;
	// Token and source are symmetric - We use token as a pivot for everything
	// These three bad boys below are allowed to get trivially read... I am too lazy to make functions
	gen_token_segment *current;
	const token       *token;
	const source_text *source;

	// Very ugly state... But it is, what it is!
	const token       *previous_token;
	const source_text *previous_source;
} gen_token_stream_v2;

typedef struct gen_pp_define_v2
{
	fckc_u64                        hash;
	source_text                     identifier;
	/* dynarry */ gen_pp_parameter *parameters;

	struct
	{
		const token       *tokens;
		const source_text *source;
		fckc_size_t        count;
	} replacement;

	// TODO: replacement list
} gen_pp_define_v2;

typedef struct gen_pp_define_v2_set
{
	fckc_size_t      capacity;
	fckc_size_t      count;
	kll_allocator   *allocator;
	gen_pp_define_v2 entries[1];
} gen_pp_define_v2_set;

typedef struct gen_pp_v2
{
	// How about... scratch memory!
	gen_pp_define_v2_set *defines;
	gen_pp_eval_stack     evals;
} gen_pp_v2;

typedef enum gen_parse_dignose_mode
{
	gen_parse_dignose_all,
	gen_parse_diagnose_unsuccessful,
	gen_parse_dignose_errors,
} gen_parse_dignose_mode;

typedef struct gen_parse_diagnostic
{
	gen_parse_diagnostic_type type;
	const char               *reason;
	const char               *file;
	const char               *function;
	fckc_size_t               line;

	gen_token_segment *segment;
	const token       *token;
} gen_parse_diagnostic;

typedef struct gen_parser_v2
{
	gen_database *gendb;
	gen_pp_v2     pp;

	gen_parse_diagnostic  *diagnostics;
	gen_parse_dignose_mode diagnostic_mode : 16;
	int                    has_errors      : 16;
} gen_parser_v2;

#define gen_pp_constant_any(inttype, operand)                                                                                              \
	((operand).type == gen_pp_op_unsigned_constant ? (inttype)(operand).value.u64 : (inttype)(operand).value.i64)

#define gen_pp_constant_binary_is_unsigned(lhs, rhs)                                                                                       \
	((lhs).type == gen_pp_op_unsigned_constant || (rhs).type == gen_pp_op_unsigned_constant)

#define gen_pp_constant_evaluation_binary_any(source, op, lhs, rhs)                                                                        \
	((gen_pp_constant_binary_is_unsigned((lhs), (rhs)))                                                                                    \
	     ? (gen_pp_op){.type      = gen_pp_op_unsigned_constant,                                                                           \
	                   .raw       = (source),                                                                                              \
	                   .value.u64 = (gen_pp_constant_any(fckc_u64, (lhs)) op gen_pp_constant_any(fckc_u64, (rhs)))}                        \
	     : (gen_pp_op){.type      = gen_pp_op_signed_constant,                                                                             \
	                   .raw       = (source),                                                                                              \
	                   .value.u64 = (gen_pp_constant_any(fckc_i64, (lhs)) op gen_pp_constant_any(fckc_i64, (rhs)))})

#define gen_pp_constant_evaluation_binary_signed(source, op, lhs, rhs)                                                                     \
	((gen_pp_op){.raw       = (source),                                                                                                    \
	             .type      = gen_pp_op_signed_constant,                                                                                   \
	             .value.i64 = ((gen_pp_constant_binary_is_unsigned((lhs), (rhs)))                                                          \
	                               ? ((gen_pp_constant_any(fckc_u64, (lhs)) op gen_pp_constant_any(fckc_u64, (rhs))) ? 1LL : 0LL)          \
	                               : ((gen_pp_constant_any(fckc_i64, (lhs)) op gen_pp_constant_any(fckc_i64, (rhs))) ? 1LL : 0LL))})

#define gen_parse_diagnostic_make(t, stream, r)                                                                                            \
	(gen_parse_diagnostic)                                                                                                                 \
	{                                                                                                                                      \
		.segment = (stream)->current, .file = __FILE__, .line = __LINE__, .function = __func__, .type = (t), .token = (stream)->token,     \
		.reason = (r)                                                                                                                      \
	}

static inline gen_parse_result gen_parse_diagnostic_result(gen_parse_diagnostic result)
{
	switch (result.type)
	{

	case gen_parse_diagnostic_ok              : return gen_parse_true;
	case gen_parse_diagnostic_incompatible    : return gen_parse_false;
	case gen_parse_diagnostic_goto_next_failed: return gen_parse_false;
	case gen_parse_diagnostic_peek_next_failed: return gen_parse_false;
	default                                   : return gen_parse_error;
	}
	return gen_parse_error;
}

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

		if (value <= (ULLONG_MAX - digit) / base)
		{
			value = value * base + digit;
		}
		else
		{
			value = ULLONG_MAX;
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

			fckc_size_t offset = 1; // Speculation for all cases but octal and hex
			switch (text[index])
			{
			// Escaped and defaulted... well, you can escape a lot
			default  : value = to_u64(text[index]); break;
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
			value = to_u64(text[index]);
		}

		sum = (sum << 8) | (value & 0xFF);
	}

	const gen_pp_op result = {
		.raw       = *raw,
		.type      = gen_pp_op_unsigned_constant,
		.value.u64 = sum,
	};
	return result;
}

static inline gen_pp_op gen_pp_op_create_op(const source_text *raw, const token *tok)
{
	gen_pp_op_type type = gen_pp_op_parsing_error;
	if (tok->category == token_category_punctuator_single)
	{
		switch (tok->type)
		{
		case token_punctuator_single_question : type = gen_pp_op_ternary; break;
		case token_punctuator_single_ampersand: type = gen_pp_op_bitwise_and; break;
		case token_punctuator_single_pipe     : type = gen_pp_op_bitwise_or; break;
		case token_punctuator_single_caret    : type = gen_pp_op_bitwise_xor; break;
		case token_punctuator_single_less     : type = gen_pp_op_less; break;
		case token_punctuator_single_greater  : type = gen_pp_op_greater; break;
		case token_punctuator_single_plus     : type = gen_pp_op_add; break;
		case token_punctuator_single_minus    : type = gen_pp_op_subtract; break;
		case token_punctuator_single_star     : type = gen_pp_op_multiply; break;
		case token_punctuator_single_slash    : type = gen_pp_op_divide; break;
		case token_punctuator_single_percent  : type = gen_pp_op_modulus; break;
		default                               : break;
		}
	}
	if (tok->category == token_category_punctuator_multi)
	{
		switch (tok->type)
		{
		case token_punctuator_multi_ampersand_ampersand: type = gen_pp_op_logical_and; break;
		case token_punctuator_multi_pipe_pipe          : type = gen_pp_op_logical_or; break;
		case token_punctuator_multi_equal_equal        : type = gen_pp_op_equal; break;
		case token_punctuator_multi_exclaim_equal      : type = gen_pp_op_not_equal; break;
		case token_punctuator_multi_less_equal         : type = gen_pp_op_less_equal; break;
		case token_punctuator_multi_greater_equal      : type = gen_pp_op_greater_equal; break;
		case token_punctuator_multi_less_less          : type = gen_pp_op_shift_left; break;
		case token_punctuator_multi_greater_greater    : type = gen_pp_op_shift_right; break;
		default                                        : break;
		}
	}
	const gen_pp_op result = {
		.raw  = *raw,
		.type = type,
	};
	return result;
}

static inline gen_pp_op gen_pp_op_create_signed_constant(const source_text *raw, fckc_i64 value)
{
	const gen_pp_op result = {.raw = *raw, .type = gen_pp_op_signed_constant, .value.i64 = value};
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

static inline gen_pp_op gen_pp_op_create_parsing_discarded(const source_text *raw)
{
	const gen_pp_op result = {
		.raw  = *raw,
		.type = gen_pp_op_parsing_discarded,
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

	fckc_size_t end;

	const char       *begin = text + offset;
	const fckc_size_t len   = raw->len - offset;
	const fckc_u64    value = to_u64(gen_pp_parse_integer(begin, len, base, &end));

	gen_pp_op result = {
		.raw       = *raw,
		.type      = gen_pp_op_signed_constant,
		.value.u64 = value,
	};

	if (base != 10 && value > to_u64(LLONG_MAX))
	{
		result.type = gen_pp_op_unsigned_constant;
	}
	for (fckc_size_t index = end; index < len; index++)
	{
		if (begin[index] == 'u' || begin[index] == 'U')
		{
			result.type = gen_pp_op_unsigned_constant;
			break;
		}
	}

	if (result.type == gen_pp_op_signed_constant)
	{
		// Can never actually have a minus unless it runs through unary lmao
		result.value.i64 = to_i64(value);
	}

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

static inline int gen_pp_eval_stack_push(gen_pp_eval_stack *stack, fckc_size_t condition)
{
	const int current = to_int(stack->depth);
	fck_assert(current < sizeof(stack->taken) * 8);
	stack->taken = (stack->taken & ~(1ULL << current)) | ((!!to_int(condition)) << current);
	stack->depth = current + 1;
	return !!to_int(condition);
}

static inline int gen_pp_eval_stack_peek(gen_pp_eval_stack *stack)
{
	if (stack->depth == 0LLU)
	{
		return 0;
	}
	const int current = to_int(stack->depth) - 1;
	return (stack->taken >> current) & 1ULL;
}

static inline void gen_pp_eval_stack_pop(gen_pp_eval_stack *stack)
{
	const int current = to_int(stack->depth);
	stack->depth      = current - 1;
}

static inline fckc_u64 source_text_hash(const source_text *text)
{
	const fckc_u64 hash = fck_hash(source_text_get(text), text->len);
	fck_assert(hash != gen_pp_define_v2_hash_unused && hash != gen_pp_define_v2_hash_tombstone);
	return hash;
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

static inline fckc_size_t gen_find(const token *tokens, fckc_size_t count, fckc_size_t idx, token tok)
{
	if (idx > count)
	{
		return 0LLU;
	}
	tokens = tokens + idx;
	count  = count - idx;

	const fckc_size_t slack = count % 16;
	const fckc_size_t simd  = count - slack;

	fckc_u8 needle;
	fck_static_assert(sizeof(tok) == sizeof(needle), "Size is not matching");
	memcpy(&needle, &tok, sizeof(tok));

	const fckc_i128 prefix = fck_simd_i128_set1_i8(needle);

	const fckc_size_t step = sizeof(fckc_i128) / sizeof(token);

	// TODO: Throughput might be better if we go with two chunks rather than 1
	{
		fckc_size_t index = 0;
		for (; index < simd; index = index + step)
		{
			const token *current = tokens + index;

			const fckc_i128 tokens = fck_simd_i128_loadu(current);
			const fckc_i128 cmp    = fck_simd_i128_cmpeq_i8(prefix, tokens);
			const fckc_u16  mask   = to_u16(fck_simd_i128_movemask_i8(cmp));
			if (mask)
			{
				const int result = fck_lszcnt_u32(mask);
				return index + result + idx + 1;
			}
		}
	}

	const token *next = tokens + simd;

	fckc_size_t accumulator = simd + idx;
	if (slack >= sizeof(fckc_u64))
	{
		// If we do not want to hit SIMD fallback, we can also adjust u64 path to handle N >= 16
		return gen_find_u64(accumulator, next, slack, needle);
	}
	if (slack >= sizeof(fckc_u32))
	{
		return gen_find_u32(accumulator, next, slack, needle);
	}
	if (slack >= sizeof(fckc_u16))
	{
		return gen_find_u16(accumulator, next, slack, needle);
	}
	if (slack >= sizeof(fckc_u8))
	{
		return gen_find_u8(accumulator, next, needle);
	}
	return 0;
}

static inline int gen_pp_constant_as_boolean(gen_pp_op op)
{
	fck_assert(op.type == gen_pp_op_signed_constant || op.type == gen_pp_op_unsigned_constant);
	return op.type == gen_pp_op_unsigned_constant ? op.value.u64 != 0LLU : op.value.i64 != 0LL;
}

static inline gen_pp_op gen_pp_constant_evaluate_unary(gen_pp_op op, token_punctuator_single_type type)
{
	if (op.type != gen_pp_op_signed_constant && op.type != gen_pp_op_unsigned_constant)
	{
		return gen_pp_op_create_parsing_error(&op.raw);
	}

	switch (type)
	{
	default                          : return gen_pp_op_create_parsing_error(&op.raw);
	case token_punctuator_single_plus: return op;
	case token_punctuator_single_minus:
		if (op.type != gen_pp_op_unsigned_constant)
		{
			op.value.u64 = -op.value.u64;
		}
		else
		{
			op.value.i64 = -op.value.i64;
		}
		return op;
	case token_punctuator_single_tilde:
		if (op.type != gen_pp_op_unsigned_constant)
		{
			op.value.u64 = ~op.value.u64;
		}
		else
		{
			op.value.i64 = ~op.value.i64;
		}
		return op;
	case token_punctuator_single_exclaim:
		if (op.type != gen_pp_op_unsigned_constant)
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

static inline gen_pp_define_v2_set *gen_pp_define_v2_set_alloc(kll_allocator *allocator, fckc_size_t capacity)
{
	const fckc_size_t     total = offsetof(gen_pp_define_v2_set, entries[capacity]);
	gen_pp_define_v2_set *set   = (gen_pp_define_v2_set *)kll_malloc(allocator, total);
	memset(set, 0, total);
	set->capacity  = capacity;
	set->count     = 0;
	set->allocator = allocator;
	return set;
}

static inline void gen_pp_define_v2_set_free(gen_pp_define_v2_set *set)
{
	// TODO: Maybe free the parameter list!
	kll_free(set->allocator, set);
}

static inline gen_pp_v2 gen_pp_v2_create(kll_allocator *allocator)
{
	const gen_pp_v2 result = {.defines = gen_pp_define_v2_set_alloc(allocator, 512)};
	return result;
}

static inline void gen_pp_v2_destroy(gen_pp_v2 *pp)
{
	gen_pp_define_v2_set_free(pp->defines);
	memset(pp, 0, sizeof(*pp));
}

static inline gen_parser_v2 gen_parser_v2_create(gen_database *gendb)
{
	kll_allocator      *allocator = kll_as_allocator(gendb->lifetime);
	const gen_parser_v2 result    = {
		   .gendb       = gendb,
		   .pp          = gen_pp_v2_create(allocator),
		   .diagnostics = fck_dynarr_new(gen_parse_diagnostic, allocator, 16),
    };
	return result;
}

static inline void gen_parser_v2_destroy(gen_parser_v2 *parser)
{
	fck_dynarr_destroy(parser->diagnostics);
	gen_pp_v2_destroy(&parser->pp);
	memset(parser, 0, sizeof(*parser));
}

static inline gen_parse_result gen_parser_v2_diagnose_raw(gen_parser_v2 *parser, const gen_token_stream_v2 *stream,
                                                          gen_parse_diagnostic_type type, const char *reason, const char *file,
                                                          const char *function, fckc_size_t line)
{
	const gen_parse_diagnostic diagnostic = {
		.type     = type,
		.function = function,
		.file     = file,
		.line     = line,
		.reason   = reason,
		.segment  = stream->current,
		.token    = stream->token,
	};
	const gen_parse_result result = gen_parse_diagnostic_result(diagnostic);

	switch (parser->diagnostic_mode)
	{
	case gen_parse_dignose_all: fck_dynarr_add(parser->diagnostics, diagnostic); break;
	case gen_parse_dignose_errors:
		if (result == gen_parse_error)
		{
			fck_dynarr_add(parser->diagnostics, diagnostic);
		}
		break;
	case gen_parse_diagnose_unsuccessful:
		if (result == gen_parse_error || result == gen_parse_false)
		{
			fck_dynarr_add(parser->diagnostics, diagnostic);
		}
		break;
	}

	parser->has_errors = parser->has_errors | (result == gen_parse_error);
	return result;
}
#define gen_parser_v2_diagnose(parser, stream, type, reason)                                                                               \
	gen_parser_v2_diagnose_raw(parser, stream, type, reason, __FILE__, __func__, __LINE__)

static inline int gen_parser_v2_broken(gen_parser_v2 *parser)
{
	return parser->has_errors;
}

static inline fckc_size_t gen_pp_define_v2_set_find(gen_pp_define_v2_set *set, source_text identifier)
{
	const fckc_size_t hash = source_text_hash(&identifier);
	for (fckc_size_t index = 0; index < set->capacity; index++)
	{
		const fckc_size_t slot   = (hash + index) % set->capacity;
		gen_pp_define_v2 *define = set->entries + slot;
		if (define->hash == gen_pp_define_v2_hash_unused)
		{
			return 0;
		}
		if (define->hash == gen_pp_define_v2_hash_tombstone)
		{
			continue;
		}

		if (source_text_equals(&define->identifier, &identifier))
		{
			return slot + 1;
		}
	}
	return 0;
}

static inline gen_pp_define_v2 *gen_pp_define_v2_set_add(gen_pp_define_v2_set **pset, source_text identifier)
{
	{
		const fckc_size_t result = gen_pp_define_v2_set_find(*pset, identifier);
		if (result)
		{
			// TODO: probably pusing a warning into diagnostic would be nice
			return (*pset)->entries + result - 1;
		}
		// fck_assert(result == 0);
		//  if (result)
		//{
		//	return (*pset)->entries + result - 1;
		//  }
	}

	gen_pp_define_v2_set *set = *pset;
	if (set->count >= set->capacity / 2)
	{
		gen_pp_define_v2_set *other = gen_pp_define_v2_set_alloc(set->allocator, set->capacity * 2);
		for (fckc_size_t index = 0; index < set->capacity; index++)
		{
			gen_pp_define_v2 *define = set->entries + index;
			if (define->hash != gen_pp_define_v2_hash_unused && define->hash != gen_pp_define_v2_hash_tombstone)
			{
				gen_pp_define_v2 *item = gen_pp_define_v2_set_add(&other, define->identifier);
				*item                  = *define;
			}
		}
		gen_pp_define_v2_set_free(set);
		set = *pset = other;
	}

	const fckc_size_t hash = source_text_hash(&identifier);
	for (fckc_size_t index = 0; index < set->capacity; index++)
	{
		const fckc_size_t slot   = (hash + index) % set->capacity;
		gen_pp_define_v2 *define = set->entries + slot;
		if (define->hash == gen_pp_define_v2_hash_unused || define->hash == gen_pp_define_v2_hash_tombstone)
		{
			memset(define, 0, sizeof(*define));
			define->hash       = hash;
			define->identifier = identifier;
			set->count         = set->count + 1;
			return define;
		}
	}
	return NULL;
}

static inline gen_pp_define_v2 *gen_pp_define_v2_set_get_at(gen_pp_define_v2_set *set, fckc_size_t index)
{
	if (index >= set->capacity)
	{
		return NULL;
	}

	gen_pp_define_v2 *define = set->entries + index;
	if (define->hash == gen_pp_define_v2_hash_tombstone || define->hash == gen_pp_define_v2_hash_unused)
	{
		return NULL;
	}
	return define;
}

static inline void gen_pp_define_v2_set_remove_at(gen_pp_define_v2_set *set, fckc_size_t index)
{
	if (index >= set->capacity)
	{
		return;
	}

	gen_pp_define_v2 *define = set->entries + index;
	if (define->hash != gen_pp_define_v2_hash_unused)
	{
		memset(define, 0, sizeof(*define));
		define->hash = gen_pp_define_v2_hash_tombstone;
	}
}

static inline void gen_pp_define_v2_set_remove(gen_pp_define_v2_set *set, source_text identifier)
{
	const fckc_size_t result = gen_pp_define_v2_set_find(set, identifier);
	if (result)
	{
		gen_pp_define_v2_set_remove_at(set, result - 1);
	}
}

static inline void gen_token_stream_v2_pop_front(gen_token_stream_v2 *stream)
{
	stream->current = stream->current->next;
}

static inline gen_token_segment *gen_token_segment_new(kll_allocator *a, source_text i, const source_text *s, const token *t, fckc_size_t c)
{
	fck_assert(c && "We NEVER accept empty segments! >:(");

	gen_token_segment *segment = (gen_token_segment *)kll_malloc(a, sizeof(*segment));
	segment->identifier        = i;
	segment->count             = c;
	segment->source            = s;
	segment->tokens            = t;
	segment->next              = NULL;
	return segment;
}

// Splits a segment into two at specified position [0, at[ and [at, count]
// In the usual case of iteration segments with an index, we then get two segments:
// - Already iterated
// - Not iterated yet
// We can then simply re-use already iterated, but not iterated yet will stay in the stream...
static inline gen_token_segment *gen_token_segment_split(kll_allocator *allocator, gen_token_segment *segment, fckc_size_t at)
{
	fck_assert(at <= segment->count);

	const source_text *s = segment->source + at;
	const token       *t = segment->tokens + at;
	fckc_size_t        c = segment->count - at;
	if (c)
	{
		gen_token_segment *split = gen_token_segment_new(allocator, segment->identifier, s, t, c);
		segment->count           = at;
		split->next              = segment->next;
		segment->next            = split;
	}

	// Ok, so c is 0, that means at is segment->count
	// This means that we can happily return segment and write our junk to it and just do not make a copy allocation
	// since there is nothing left
	return segment;
}

static inline fckc_size_t gen_token_segment_offset(const gen_token_segment *segment, const token *tok)
{
	fck_assert(segment);

	// I seriously, SERIOUSLY need to rethink this function...
	if (tok == NULL)
	{
		// OHHH what could go wrong, fuck me
		return segment->count;
	}

	const token *end = segment->tokens + segment->count;
	fck_assert(tok < end && tok >= segment->tokens);
	const fckc_size_t offset = to_size_t(tok - segment->tokens);
	return offset;
}

static inline fckc_size_t gen_token_segment_distance(gen_token_segment *bs, const token *bt, gen_token_segment *es, const token *et)
{
	if (bs == es)
	{
		const fckc_size_t offset = gen_token_segment_offset(bs, bt);
		const fckc_size_t delta  = gen_token_segment_offset(es, et) - offset;
		return delta;
	}
	{
		const fckc_size_t offset = gen_token_segment_offset(bs, bt);

		// Let's start accumulating begin and end
		fckc_size_t accumulator = (bs->count - offset) + gen_token_segment_offset(es, et);
		// Now everything in between
		for (gen_token_segment *current = bs->next; current && current != es; current = current->next)
		{
			accumulator = accumulator + current->count;
		}
		return accumulator;
	}
}

static inline fckc_size_t gen_token_stream_v2_distance(gen_token_stream_v2 *stream, gen_token_segment *es, const token *et)
{
	fck_assert(stream->current);

	if (stream->current == es)
	{
		// Relative offset
		const fckc_size_t offset = to_size_t(et - stream->token);
		return offset;
	}
	else
	{
		// Active segment only cares about the relative to the end count
		const gen_token_segment *current = stream->current;
		fckc_size_t              sum     = gen_token_segment_offset(current, stream->token);

		for (current = current->next; current; current = current->next)
		{
			if (current == es)
			{
				const fckc_size_t offset = to_size_t(et - stream->current->tokens);
				return sum + offset;
			}
			// All inactive segments add their whole count since we have not reach target segment yet
			sum = sum + current->count;
		}
		return sum;
	}
}

static inline int gen_token_stream_v2_find(const gen_token_stream_v2 *stream, token tok, gen_token_segment **segment, const token **token)
{
	gen_token_segment *current = stream->current;
	if (current == NULL)
	{
		return 0;
	}

	{
		const fckc_size_t offset = gen_token_segment_offset(current, stream->token);
		fck_assert(offset <= current->count);
		// TODO: Fix signature when done here and we remove the v1 junk
		const fckc_size_t result = gen_find(current->tokens, current->count, offset, tok);
		if (result)
		{
			const fckc_size_t at = result - 1;
			*segment             = current;
			*token               = current->tokens + at;
			return 1;
		}
	}

	for (current = current->next; current; current = current->next)
	{
		const fckc_size_t result = gen_find(current->tokens, current->count, 0, tok);
		if (result)
		{
			const fckc_size_t at = result - 1;
			*segment             = current;
			*token               = current->tokens + at;
			return 1;
		}
	}

	return 0;
}

static inline void gen_token_stream_v2_push(gen_token_stream_v2 *stream, source_text i, const source_text *s, const token *t, fckc_size_t c)
{
	if (c == 0)
	{
		// Maybe we can assert on it, we will see! But the stream SHALL NOT have 0 segments
		return;
	}
	fck_assert(s);
	fck_assert(t);

	kll_allocator *allocator = kll_as_allocator(stream->allocator);
	if (stream->current)
	{
		// split returns already visited up to position at
		// We reuse that segment and push front to it :)
		// We split on at + 1 since we are splitting on AT causing [0; at[ [at; count]
		const fckc_size_t  at      = gen_token_segment_offset(stream->current, stream->token);
		gen_token_segment *visited = gen_token_segment_split(allocator, stream->current, at + 1);
		visited->source            = s;
		visited->tokens            = t;
		visited->count             = c;
		visited->identifier        = i;
	}
	else
	{
		gen_token_segment *segment = gen_token_segment_new(allocator, i, s, t, c);
		stream->current = stream->first = segment;
	}

	//
	// stream->previous_source = stream->source;
	// stream->previous_token  = stream->token;
	// stream->source = stream->current->source;
	// stream->token  = stream->current->tokens;
}

static inline void gen_token_stream_v2_jump(gen_token_stream_v2 *stream, gen_token_segment *segment, const token *tok)
{
	stream->previous_source = stream->source;
	stream->previous_token  = stream->token;

	const fckc_size_t offset = gen_token_segment_offset(segment, tok);
	stream->current          = segment;
	stream->token            = tok;
	stream->source           = segment->source + offset;
}

static inline int gen_token_stream_v2_peek_next(gen_token_stream_v2 *stream, const source_text **source, const token **tok)
{
	if (stream->current == NULL)
	{
		return 0;
	}

	// New segment got pushed but current is still on old one! :)
	const token *end = stream->current->tokens + stream->current->count;
	if (!(stream->token >= stream->current->tokens && stream->token < end))
	{
		if (source)
		{
			*source = stream->current->source;
		}
		if (tok)
		{
			*tok = stream->current->tokens;
		}
		return 1;
	}

	if (stream->token + 1 < end)
	{
		if (source)
		{
			*source = stream->source + 1;
		}
		if (tok)
		{
			*tok = stream->token + 1;
		}
		return 1;
	}

	if (stream->current->next == NULL)
	{
		return 0;
	}

	if (source)
	{
		*source = stream->current->next->source;
	}

	if (tok)
	{
		*tok = stream->current->next->tokens;
	}
	return 1;
}

static inline int gen_token_stream_v2_has(gen_token_stream_v2 *stream)
{
	if (stream->current == NULL)
	{
		return 0;
	}
	if (stream->token == NULL || stream->source == NULL)
	{
		return 0;
	}
	return 1;
}

static inline int gen_token_stream_v2_next(gen_token_stream_v2 *stream)
{
	if (stream->current == NULL)
	{
		fck_assert(stream->token == NULL && stream->source == NULL);
		return 0;
	}

	stream->previous_source = stream->source;
	stream->previous_token  = stream->token;

	// This should implicitly be a null check too! :)
	// CHUNKS CANNOT EVER BE NULL!!
	if (!(stream->token >= stream->current->tokens && stream->token < stream->current->tokens + stream->current->count))
	{
		stream->token  = stream->current->tokens;
		stream->source = stream->current->source;
	}
	else
	{
		const token *end = stream->current->tokens + stream->current->count;
		stream->token    = stream->token + 1;
		stream->source   = stream->source + 1;
		if (stream->token == end)
		{
			gen_token_stream_v2_pop_front(stream);
			if (stream->current == NULL)
			{
				return 0;
			}
			stream->token  = stream->current->tokens;
			stream->source = stream->current->source;
		}
	}
	return 1;
}

static inline void gen_token_stream_v2_goto(gen_token_stream_v2 *stream, token needle)
{
	gen_token_segment *segment;
	const token       *target;
	if (gen_token_stream_v2_find(stream, needle, &segment, &target))
	{
		gen_token_stream_v2_jump(stream, segment, target);
	}
}

static inline gen_token_stream_v2 gen_token_stream_v2_create(gen_database *gendb, const char *name, struct token_soa *soa)
{
	// Unsure for now what allocator to use...
	gen_token_stream_v2 result = {.allocator = kll_as_allocator(gendb->lifetime)};

	const source_text *source;
	const token       *tokens;
	const fckc_size_t  count      = token_soa_split_const(soa, &source, &tokens);
	const source_text  identifier = source_text_from_string_length(name, strlen(name));
	gen_token_stream_v2_push(&result, identifier, source, tokens, count);
	return result;
}

static inline gen_pp_op gen_parse_v2_preprocessor_definition(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	const int parens = token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_lparen);
	if (parens)
	{
		gen_token_stream_v2_next(stream);
	}

	// TODO: Deal with defined correctly
	fck_assert(token_of(*stream->token, token_category_common));
	const fckc_size_t result = gen_pp_define_v2_set_find(parser->pp.defines, *stream->source);

	gen_pp_op left = gen_pp_op_create_signed_constant(stream->source, result ? 1 : 0);

	if (parens)
	{
		gen_token_stream_v2_next(stream);
		const int parens_closed = token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_rparen);
		if (!parens_closed)
		{
			left = gen_pp_op_create_parsing_error(stream->source);
		}
	}
	return left;
}

static inline void gen_parse_v2_preprocessor_include(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_include));
	gen_token_stream_v2_next(stream);

	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_header_name));

	const source_text *source = stream->source;
	const gen_entry   *header = gen_database_get(parser->gendb, source_text_get(source), source->len);
	if (header)
	{
		const source_text *source;
		const token       *tokens;
		const fckc_size_t  count      = token_soa_split_const(header->soa, &source, &tokens);
		const source_text  identifier = source_text_from_string_length(header->name, strlen(header->name));
		gen_token_stream_v2_push(stream, identifier, source, tokens, count);
	}
}
static inline gen_pp_op gen_parse_v2_preprocessor_binary(gen_pp_op op, gen_pp_op lhs, gen_pp_op rhs)
{
	switch (op.type)
	{
	// logical and/or are handled by the caller to skip evaluation of right/left under their respective conditions
	case gen_pp_op_logical_or   : return gen_pp_op_create_parsing_error(&op.raw);
	case gen_pp_op_logical_and  : return gen_pp_op_create_parsing_error(&op.raw);
	case gen_pp_op_bitwise_or   : return gen_pp_constant_evaluation_binary_any(op.raw, |, lhs, rhs);
	case gen_pp_op_bitwise_xor  : return gen_pp_constant_evaluation_binary_any(op.raw, ^, lhs, rhs);
	case gen_pp_op_bitwise_and  : return gen_pp_constant_evaluation_binary_any(op.raw, &, lhs, rhs);
	case gen_pp_op_equal        : return gen_pp_constant_evaluation_binary_signed(op.raw, ==, lhs, rhs);
	case gen_pp_op_not_equal    : return gen_pp_constant_evaluation_binary_signed(op.raw, !=, lhs, rhs);
	case gen_pp_op_less         : return gen_pp_constant_evaluation_binary_signed(op.raw, <, lhs, rhs);
	case gen_pp_op_greater      : return gen_pp_constant_evaluation_binary_signed(op.raw, >, lhs, rhs);
	case gen_pp_op_less_equal   : return gen_pp_constant_evaluation_binary_signed(op.raw, <=, lhs, rhs);
	case gen_pp_op_greater_equal: return gen_pp_constant_evaluation_binary_signed(op.raw, >=, lhs, rhs);
	case gen_pp_op_shift_left   : return gen_pp_constant_evaluation_binary_any(op.raw, <<, lhs, rhs);
	case gen_pp_op_shift_right  : return gen_pp_constant_evaluation_binary_any(op.raw, >>, lhs, rhs);
	case gen_pp_op_add          : return gen_pp_constant_evaluation_binary_any(op.raw, +, lhs, rhs);
	case gen_pp_op_subtract     : return gen_pp_constant_evaluation_binary_any(op.raw, -, lhs, rhs);
	case gen_pp_op_multiply     : return gen_pp_constant_evaluation_binary_any(op.raw, *, lhs, rhs);
	case gen_pp_op_divide       : return gen_pp_constant_evaluation_binary_any(op.raw, /, lhs, rhs);
	case gen_pp_op_modulus      : return gen_pp_constant_evaluation_binary_any(op.raw, %, lhs, rhs);
	default                     : return gen_pp_op_create_parsing_error(&op.raw);
	}
}

static inline gen_pp_op gen_parse_v2_preprocessor_evaluate(gen_parser_v2 *p, gen_token_stream_v2 *s, int prec, gen_eval_mode mode);

static gen_pp_op gen_parse_v2_preprocessor_logical_and(gen_parser_v2 *p, gen_token_stream_v2 *stream, gen_pp_op left, gen_eval_mode mode)
{
	const int precedence = gen_pp_op_precedence(gen_pp_op_logical_and);
	const int compute    = mode == gen_eval_compute && gen_pp_constant_as_boolean(left);

	gen_pp_op right = gen_parse_v2_preprocessor_evaluate(p, stream, precedence, compute);
	if (mode == gen_eval_compute)
	{
		const source_text source = source_text_from_literal("&&");
		left                     = gen_pp_constant_evaluation_binary_signed(source, &&, left, right);
	}
	return left;
}

static gen_pp_op gen_parse_v2_preprocessor_logical_or(gen_parser_v2 *p, gen_token_stream_v2 *stream, gen_pp_op left, gen_eval_mode mode)
{
	const int precedence = gen_pp_op_precedence(gen_pp_op_logical_or);
	const int compute    = mode == gen_eval_compute && !gen_pp_constant_as_boolean(left);

	gen_pp_op right = gen_parse_v2_preprocessor_evaluate(p, stream, precedence, compute);
	if (mode == gen_eval_compute)
	{
		const source_text source = source_text_from_literal("||");
		left                     = gen_pp_constant_evaluation_binary_signed(source, &&, left, right);
	}
	return left;
}

static gen_pp_op gen_parse_v2_preprocessor_ternary(gen_parser_v2 *p, gen_token_stream_v2 *stream, gen_pp_op condition, gen_eval_mode mode)
{
	const int precedence = gen_pp_op_precedence(gen_pp_op_ternary);

	const int is_true      = gen_pp_constant_as_boolean(condition);
	const int compute_true = mode == gen_eval_compute && gen_pp_constant_as_boolean(condition);

	gen_pp_op op_true = gen_parse_v2_preprocessor_evaluate(p, stream, precedence, compute_true);

	if (!token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_colon))
	{
		return gen_pp_op_create_parsing_error(stream->source);
	}

	gen_token_stream_v2_next(stream);

	const int compute_false = mode == gen_eval_compute && !is_true;

	gen_pp_op op_false = gen_parse_v2_preprocessor_evaluate(p, stream, precedence, compute_false);
	return is_true ? op_true : op_false;
}

static inline const gen_pp_define_v2 *gen_pp_definition_of(gen_parser_v2 *parser, source_text identifier)
{
	const fckc_size_t result = gen_pp_define_v2_set_find(parser->pp.defines, identifier);
	if (result)
	{
		const gen_pp_define_v2 *define = gen_pp_define_v2_set_get_at(parser->pp.defines, result - 1);
		return define;
	}
	return NULL;
}

// Idk if merge is good name
static int gen_parse_v2_preprocessor_merge(gen_parser_v2 *parser, gen_token_stream_v2 *stream, source_text lhs, source_text rhs)
{
	struct token_soa *soa = gen_tokenise_glue(parser->gendb->lifetime, lhs, rhs);

	const source_text *source;
	const token       *tokens;
	const fckc_size_t  count = token_soa_split_const(soa, &source, &tokens);
	if (count)
	{
		gen_token_stream_v2_push(stream, stream->current->identifier, source, tokens, count);
		return 1;
	}
	return 0;
}

static int gen_pp_condition_v2_function(gen_parser_v2 *parser, gen_token_stream_v2 *stream, const gen_pp_define_v2 *def)
{
	if (!token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_lparen))
	{
		return 0;
	}

	if (!gen_token_stream_v2_next(stream))
	{
		return 0;
	}

	const fckc_size_t parameter_count = fck_dynarr_count(def->parameters);

	kll_allocator        *temp      = kll_as_allocator(parser->gendb->temp);
	gen_pp_define_v2_set *arguments = gen_pp_define_v2_set_alloc(temp, parameter_count * 2);

	{
		fckc_size_t parameter_index = 0;

		gen_token_segment *bs = stream->current;
		const token       *bt = stream->token;

		gen_token_segment *es = NULL;
		const token       *et = NULL;

		int depth = 0;
		while (gen_token_stream_v2_has(stream))
		{
			const token *current = stream->token;
			if (token_of(*current, token_category_punctuator_single))
			{
				switch (current->type)
				{
				case token_punctuator_single_lparen: depth = depth + 1; break;
				case token_punctuator_single_rparen:
					if (depth == 0)
					{
						es = stream->current;
						et = stream->token;
					}
					depth = depth - 1;
					break;
				// case token_punctuator_single_rparen: end = depth-- == 0 ? gen_token_stream_current(stream) : invalid; break;
				case token_punctuator_single_comma:
					if (depth == 0)
					{
						es = stream->current;
						et = stream->token;
					}
					break;
				default: break;
				}
			}

			// Fix up the flow a little
			if (!(token_is(*current, token_category_punctuator_single, token_punctuator_single_rparen) && depth < 0))
			{
				gen_token_stream_v2_next(stream);
			}

			if (es != NULL && et != NULL)
			{
				if (parameter_index >= parameter_count - 1 && depth >= 0)
				{
					continue;
				}
				const gen_pp_parameter *parameter = def->parameters + fck_min(parameter_count - 1, parameter_index);

				const fckc_size_t count = gen_token_segment_distance(bs, bt, es, et);
				struct token_soa *soa   = token_soa_new(temp, count * 2);

				if (bs == es)
				{
					// This is probably happening 100% of the times
					const fckc_size_t offset = gen_token_segment_offset(bs, bt);
					token_soa_add_range(temp, &soa, bs->source + offset, bt, count);
				}
				else
				{
					// I actually have zero clue how to test this LOL
					// Seriously... Is that even possible
					{
						const fckc_size_t offset = gen_token_segment_offset(bs, bt);
						const fckc_size_t c      = bs->count - offset;
						token_soa_add_range(temp, &soa, bs->source + offset, bt, c);
					}

					for (gen_token_segment *current = bs->next; current != es; current = current->next)
					{
						token_soa_add_range(temp, &soa, current->source, current->tokens, current->count);
					}

					{
						const fckc_size_t offset = gen_token_segment_offset(es, et);
						token_soa_add_range(temp, &soa, es->source, es->tokens, offset);
					}
				}

				gen_pp_define_v2 *arg = gen_pp_define_v2_set_add(&arguments, parameter->source);
				arg->parameters       = NULL;

				arg->replacement.count = token_soa_split_const(soa, &arg->replacement.source, &arg->replacement.tokens);

				bs = stream->current;
				bt = stream->token;

				es = NULL;
				et = NULL;

				parameter_index = parameter_index + 1;
			}

			if (depth < 0)
			{
				break;
			}
		}

		if (depth >= 0)
		{
			// TODO: Report
			return 0;
		}
	}

	{
		kll_allocator *allocator = kll_as_allocator(parser->gendb->lifetime);

		const fckc_size_t attempted_count = def->replacement.count + arguments->capacity;
		struct token_soa *replacement     = token_soa_new(allocator, attempted_count);

		// Hm... I think we can vectorise this!
		for (fckc_size_t index = 0; index < def->replacement.count; index = index + 1)
		{
			const token       *tok    = def->replacement.tokens + index;
			const source_text *source = def->replacement.source + index;
			if (token_of(*tok, token_category_common))
			{
				const fckc_size_t result = gen_pp_define_v2_set_find(arguments, *source);
				if (result)
				{
					const gen_pp_define_v2 *target = gen_pp_define_v2_set_get_at(arguments, result - 1);

					const source_text *s = target->replacement.source;
					const token       *t = target->replacement.tokens;
					const fckc_size_t  c = target->replacement.count;

					token_soa_add_range(allocator, &replacement, s, t, c);
					continue;
				}
			}
			token_soa_add(allocator, &replacement, source, tok);
		}
		{
			const source_text *s;
			const token       *t;
			const fckc_size_t  c = token_soa_split_const(replacement, &s, &t);
			gen_token_stream_v2_push(stream, def->identifier, s, t, c);
		}
	}

	return 1;
}

// TODO: gen_parse_result and do the define->identifier and segment->identifier check in here
static gen_parse_result gen_pp_condition_v2_expand(gen_parser_v2 *parser, gen_token_stream_v2 *stream, const gen_pp_define_v2 *def)
{
	if (source_text_equals(&def->identifier, &stream->current->identifier))
	{
		return gen_parse_false;
	}

	if (def->parameters == NULL)
	{
		gen_token_stream_v2_push(stream, def->identifier, def->replacement.source, def->replacement.tokens, def->replacement.count);
	}
	else
	{
		gen_token_stream_v2_next(stream);
		if (fck_dynarr_count(def->parameters))
		{
			if (!gen_pp_condition_v2_function(parser, stream, def))
			{
				return 0;
			}
		}
		else
		{
			if (!token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_lparen))
			{
				return 0;
			}

			if (!gen_token_stream_v2_next(stream))
			{
				return 0;
			}

			if (!token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_rparen))
			{
				return 0;
			}

			gen_token_stream_v2_push(stream, def->identifier, def->replacement.source, def->replacement.tokens, def->replacement.count);
		}
	}
	return 1;
}

static gen_parse_result gen_pp_condition_v2_maybe_concat(gen_parser_v2 *p, gen_token_stream_v2 *s)
{
	const token *target = s->token;
	if (!token_is(*target, token_category_punctuator_multi, token_punctuator_multi_hash_hash))
	{
		// Maybe revising all that would be a bit healthy lmao
		if (!gen_token_stream_v2_peek_next(s, NULL, &target))
		{
			return gen_parser_v2_diagnose(p, s, gen_parse_diagnostic_peek_next_failed, "No next token left");
		}

		if (!token_is(*target, token_category_punctuator_multi, token_punctuator_multi_hash_hash))
		{
			return gen_parse_false;
			// return gen_parser_v2_diagnose(p, s, gen_parse_diagnostic_incompatible, "No (##) token in next detected");
		}
		gen_token_stream_v2_next(s);
	}

	{
		const source_text *lhs = s->previous_source;
		if (gen_token_stream_v2_next(s))
		{
			const source_text *rhs = s->source;

			if (gen_parse_v2_preprocessor_merge(p, s, *lhs, *rhs))
			{
				return gen_parser_v2_diagnose(p, s, gen_parse_diagnostic_ok, "Merged lhs##rhs into result and moved it into stream");
			}
			return gen_parser_v2_diagnose(p, s, gen_parse_diagnostic_nonsense, "Token merge yielded no reasult");
		}
		return gen_parser_v2_diagnose(p, s, gen_parse_diagnostic_out_of_tokens, "(##) requires token on right-hand side");
	}
	return gen_parse_false;
	//	return gen_parser_v2_diagnose(p, s, gen_parse_diagnostic_incompatible, "No (##) token in next detected");
}

static inline gen_pp_op gen_pp_condition_v2_prefix(gen_parser_v2 *parser, gen_token_stream_v2 *stream, gen_eval_mode mode)
{
	gen_pp_op left = gen_pp_op_create_parsing_discarded(stream->source);

	{
		const gen_parse_result result = gen_pp_condition_v2_maybe_concat(parser, stream);
		if (result == gen_parse_true)
		{
			gen_token_stream_v2_next(stream);
			left = gen_pp_condition_v2_prefix(parser, stream, mode);
			return left;
		}
		if (result == gen_parse_error)
		{
			left = gen_pp_op_create_parsing_error(stream->source);
			return left;
		}
	}

	if (token_of(*stream->token, token_category_common))
	{
		// I Think. this is a-la standard...
		left = gen_pp_op_create_signed_constant(stream->source, 0LL);

		const gen_pp_define_v2 *define = gen_pp_definition_of(parser, *stream->source);

		// If not defined, we use the constant 0, because it's C, lol
		if (define)
		{
			if (define->replacement.count == 0)
			{
				// If macro is just defined and nothing comes out of it, well, same shit...
				// This is VERY MUCH a real FUCKING edge case
				return left;
			}

			const gen_parse_result result = gen_pp_condition_v2_expand(parser, stream, define);
			if (result == gen_parse_false)
			{
				// Expansion was not possible, we just use the zero constant
				return left;
			}
			if (result == gen_parse_true)
			{
				if (!gen_token_stream_v2_next(stream))
				{
					left = gen_pp_op_create_parsing_error(stream->source);
					return left;
				}
				left = gen_pp_condition_v2_prefix(parser, stream, mode);
				return left;
			}
			left = gen_pp_op_create_parsing_error(stream->source);
			return left;
		}
		return left;
	}
	if (token_is(*stream->token, token_category_preprocessor, token_preprocessor_defined))
	{
		gen_token_stream_v2_next(stream);
		left = gen_parse_v2_preprocessor_definition(parser, stream);
		return left;
	}
	if (token_of(*stream->token, token_category_constant))
	{
		if (mode == gen_eval_compute)
		{
			if (stream->token->type == token_constant_integer)
			{
				left = gen_pp_op_parse_from_integer(stream->source);
				return left;
			}
			if (stream->token->type == token_constant_char)
			{
				left = gen_pp_op_parse_from_char_literal(stream->source);
				return left;
			}
			left = gen_pp_op_create_parsing_error(stream->source);
		}
		return left;
	}

	if (token_of(*stream->token, token_category_punctuator_single))
	{
		switch (stream->token->type)
		{
		default                             : break;
		case token_punctuator_single_plus   :
		case token_punctuator_single_minus  :
		case token_punctuator_single_tilde  :
		case token_punctuator_single_exclaim: {
			const token_punctuator_single_type type = stream->token->type;

			// 1. Advance, since we now know what we are
			gen_token_stream_v2_next(stream);
			// 2. Compute the next prefix
			left = gen_pp_condition_v2_prefix(parser, stream, mode);
			// 3. Process the unary
			if (mode == gen_eval_compute)
			{
				left = gen_pp_constant_evaluate_unary(left, type);
			}
			// No need to advance-return, we get it from step 2
			return left;
		}
		case token_punctuator_single_lparen:
			gen_token_stream_v2_next(stream);
			left = gen_parse_v2_preprocessor_evaluate(parser, stream, 0, mode);
			// Do we want to crash or do we prefer just "trying" our best
			fck_assert(token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_rparen));
			return left;
			break;
		}
	}
	// Unsure why I wpould need to do next on error-ing..., so I am not doing it for now
	left = gen_pp_op_create_parsing_error(stream->source);
	return left;
}

static void gen_pp_condition_v2_infix(gen_parser_v2 *parser, gen_token_stream_v2 *stream, gen_pp_op *left, int prec, gen_eval_mode mode)
{
	while (gen_token_stream_v2_has(stream))
	{
		const gen_parse_result result = gen_pp_condition_v2_maybe_concat(parser, stream);
		if (result == gen_parse_true)
		{
			gen_token_stream_v2_next(stream);
			continue;
		}
		if (result == gen_parse_error)
		{
			*left = gen_pp_op_create_parsing_error(stream->source);
			return;
		}

		if (token_of(*stream->token, token_category_common))
		{
			const gen_pp_define_v2 *define = gen_pp_definition_of(parser, *stream->source);
			if (define)
			{
				const gen_parse_result result = gen_pp_condition_v2_expand(parser, stream, define);
				if (result != gen_parse_true)
				{
					// Having just an identifier in pp conditional is not legal. It is pretty useless tbh on an infix
					*left = gen_pp_op_create_parsing_error(stream->source);
					break;
				}
			}
			gen_token_stream_v2_next(stream);
			// if (gen_pp_condition_v2_concat(parser, stream, &error))
			//{
			//	continue;
			// }
			continue;

			// WAIT. WHAT ABOUT CASTS? (int)(SOME_NUMBER)
			// In this paticular - Let's get to it when it happens
			// I think we can only "cast" with the STDINT constant utility
			// *left = gen_pp_op_create_parsing_error(stream->source);
			// break;
		}

		fck_assert(!token_is(*stream->token, token_category_punctuator_multi, token_punctuator_multi_hash_hash));

		// Operation - Midfix hehehehe
		const gen_pp_op infix           = gen_pp_op_create_op(stream->source, stream->token);
		const int       next_precedence = gen_pp_op_precedence(infix.type);
		if (next_precedence < prec)
		{
			break;
		}

		if (!gen_token_stream_v2_next(stream))
		{
			*left = gen_pp_op_create_parsing_error(stream->source);
			break;
		}

		// We have our operator - Next for operand
		switch (infix.type)
		{
		case gen_pp_op_logical_or : *left = gen_parse_v2_preprocessor_logical_or(parser, stream, *left, mode); break;
		case gen_pp_op_logical_and: *left = gen_parse_v2_preprocessor_logical_and(parser, stream, *left, mode); break;
		case gen_pp_op_ternary    : *left = gen_parse_v2_preprocessor_ternary(parser, stream, *left, mode); break;
		default                   : {
			// Postfix
			const gen_pp_op right = gen_parse_v2_preprocessor_evaluate(parser, stream, next_precedence, mode);
			if (mode)
			{
				const gen_pp_op result = gen_parse_v2_preprocessor_binary(infix, *left, right);
				*left                  = result;
			}
			break;
		}
		}
	}
}

static inline gen_pp_op gen_parse_v2_preprocessor_evaluate(gen_parser_v2 *parser, gen_token_stream_v2 *stream, int prec, gen_eval_mode mode)
{
	gen_pp_op left = gen_pp_condition_v2_prefix(parser, stream, mode);
	// We collapse the whole infix + postfix evaluation INTO left
	gen_token_stream_v2_next(stream);
	gen_pp_condition_v2_infix(parser, stream, &left, prec, mode);
	return left;
}

typedef struct gen_token_stream_v2_pp_block_state
{
	// Trying something out here with const members...
	const fckc_size_t step;

	// WE ENTER when we know we are WITHIN AT LEAST ONE SCOPE!
	int depth;

	const fckc_i128 mif;
	const fckc_i128 mifdef;
	const fckc_i128 mifndef;

	const fckc_i128 melif;
	const fckc_i128 melifdef;
	const fckc_i128 melifndef;
	const fckc_i128 melse;

	const fckc_i128 mendif;
} gen_token_stream_v2_pp_block_state;

// static inline int gen_token_stream_v2_skip_pp_block_speculate(gen_token_stream_v2_pp_block_state *state, const token **current)
//{
//	const fckc_i128 tokens = fck_simd_i128_loadu(*current);
//
//	fckc_i128 inc = fck_simd_i128_cmpeq_i8(tokens, state->mif);
//	inc           = fck_simd_i128_or(inc, fck_simd_i128_cmpeq_i8(tokens, state->mifdef));
//	inc           = fck_simd_i128_or(inc, fck_simd_i128_cmpeq_i8(tokens, state->mifndef));
//
//	fckc_i128 branch = fck_simd_i128_cmpeq_i8(tokens, state->melif);
//	branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, state->melifdef));
//	branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, state->melifndef));
//	branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, state->melse));
//
//	const fckc_i128 dec = fck_simd_i128_cmpeq_i8(tokens, state->mendif);
//
//	const fckc_u16 increments = to_u16(fck_simd_i128_movemask_i8(inc));
//	const fckc_u16 decrements = to_u16(fck_simd_i128_movemask_i8(dec));
//
//	fckc_u16 terminates = to_u16(fck_simd_i128_movemask_i8(fck_simd_i128_or(dec, branch)));
//	while (terminates)
//	{
//		const int      at          = fck_lszcnt_u32(terminates);
//		const fckc_u16 smear       = to_u16((1u << at) - 1u);
//		const int      speculation = state->depth + fck_popcnt_u32(increments & smear) - fck_popcnt_u32(decrements & smear);
//
//		if (speculation == 0)
//		{
//
//			return 1;
//		}
//
//		terminates = terminates & (terminates - 1u);
//	}
//	state->depth = state->depth + fck_popcnt_u32(increments) - fck_popcnt_u32(decrements);
// }

static inline int gen_token_stream_v2_skip_pp_block_current(gen_token_stream_v2_pp_block_state *state, gen_token_stream_v2 *stream)
{
	gen_token_segment *segment = stream->current;
	const token       *current = stream->token;

	const fckc_size_t offset   = gen_token_segment_offset(segment, current);
	const fckc_size_t rest     = segment->count - offset;
	const fckc_size_t slack    = rest % state->step;
	const fckc_size_t simd     = rest - slack;
	const token      *simd_end = current + simd;

	// fckc_i128         incrementors[]     = {state->mif, state->mifdef, state->mifndef};
	// const fckc_size_t incrementors_count = fck_arraysize(incrementors);
	//
	// fckc_i128         branchors[]     = {state->melif, state->melifndef, state->melifndef, state->melse};
	// const fckc_size_t branchors_count = fck_arraysize(branchors);
	//
	// fckc_i128         decrementors[] = {state->mendif};
	// const fckc_size_t dcrementors_count = fck_arraysize(decrementors);

	for (; current < simd_end; current = current + state->step)
	{
		const fckc_i128 tokens = fck_simd_i128_loadu(current);

		fckc_i128 inc = fck_simd_i128_cmpeq_i8(tokens, state->mif);
		inc           = fck_simd_i128_or(inc, fck_simd_i128_cmpeq_i8(tokens, state->mifdef));
		inc           = fck_simd_i128_or(inc, fck_simd_i128_cmpeq_i8(tokens, state->mifndef));

		fckc_i128 branch = fck_simd_i128_cmpeq_i8(tokens, state->melif);
		branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, state->melifdef));
		branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, state->melifndef));
		branch           = fck_simd_i128_or(branch, fck_simd_i128_cmpeq_i8(tokens, state->melse));

		const fckc_i128 dec = fck_simd_i128_cmpeq_i8(tokens, state->mendif);

		const fckc_u16 increments = to_u16(fck_simd_i128_movemask_i8(inc));
		const fckc_u16 decrements = to_u16(fck_simd_i128_movemask_i8(dec));

		fckc_u16 terminates = to_u16(fck_simd_i128_movemask_i8(fck_simd_i128_or(dec, branch)));
		while (terminates)
		{
			const int      at          = fck_lszcnt_u32(terminates);
			const fckc_u16 smear       = to_u16((1u << at) - 1u);
			const int      speculation = state->depth + fck_popcnt_u32(increments & smear) - fck_popcnt_u32(decrements & smear);

			if (speculation == 0)
			{
				// JUMPING ON that thing...
				gen_token_stream_v2_jump(stream, segment, current + at);
				// we should be done! :)
				return 1;
			}

			terminates = terminates & (terminates - 1u);
		}
		state->depth = state->depth + fck_popcnt_u32(increments) - fck_popcnt_u32(decrements);
	}

	// token intermediate[sizeof(fckc_i128)] = {0};
	// memcpy(intermediate, current, slack);

	// Instead of this and the for-loop shit of pivot, it should be nicer to iteratae in x16
	// groups and memcpy them into a temp array
	{
		for (fckc_size_t index = 0; index < slack; index = index + 1)
		{
			const token *tok = current + index;
			if (tok->category == token_category_preprocessor)
			{
				switch (tok->type)
				{
				default                       : break;
				case token_preprocessor_if    :
				case token_preprocessor_ifdef :
				case token_preprocessor_ifndef: state->depth = state->depth + 1; break;

				case token_preprocessor_elif:
				case token_preprocessor_elifdef:
				case token_preprocessor_elifndef:
				case token_preprocessor_else:
					if (state->depth == 0)
					{
						gen_token_stream_v2_jump(stream, segment, tok);
						// We are back on the same level - Time to go into the other branches! :)
						return 1;
					}
					break;

				case token_preprocessor_endif:
					state->depth = state->depth - 1;
					if (state->depth < 0)
					{
						gen_token_stream_v2_jump(stream, segment, tok);
						// We literally broke out into negative space!
						return 1;
					}
					break;
				}
			}
		}
	}
	// We never broke out early... sooo... we need to jump over it!
	gen_token_stream_v2_jump(stream, segment->next, segment->next->tokens);
	return 0;
}

static inline fckc_i128 gen_pp_simd_mask(token_preprocessor_type type)
{
	const token tok = make_token(token_category_preprocessor, type);

	fckc_u8 value;
	memcpy(&value, &tok, sizeof(tok));

	const fckc_i128 mask = fck_simd_i128_set1_i8(value);
	return mask;
}

static inline void gen_token_stream_v2_skip_pp_block(gen_token_stream_v2 *stream)
{
	// TODO: This shit needs some testing cross segment...
	gen_token_stream_v2_pp_block_state state = {
		.step      = sizeof(fckc_i128) / sizeof(token),
		.mif       = gen_pp_simd_mask(token_preprocessor_if),
		.mifdef    = gen_pp_simd_mask(token_preprocessor_ifdef),
		.mifndef   = gen_pp_simd_mask(token_preprocessor_ifndef),
		.melif     = gen_pp_simd_mask(token_preprocessor_elif),
		.melifdef  = gen_pp_simd_mask(token_preprocessor_elifdef),
		.melifndef = gen_pp_simd_mask(token_preprocessor_elifndef),
		.melse     = gen_pp_simd_mask(token_preprocessor_else),
		.mendif    = gen_pp_simd_mask(token_preprocessor_endif),
	};

	// TODO: This bad boy loops endless
	while (stream->current)
	{
		if (gen_token_stream_v2_skip_pp_block_current(&state, stream))
		{
			break;
		}
	}
}

static inline int gen_parse_v2_preprocessor_conditional_statement(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	gen_token_stream_v2_next(stream);

	const gen_pp_op result = gen_parse_v2_preprocessor_evaluate(parser, stream, 0, gen_eval_compute);
	if (!gen_pp_eval_stack_push(&parser->pp.evals, gen_pp_constant_as_boolean(result)))
	{
		gen_token_stream_v2_skip_pp_block(stream);
		return 1;
	}
	return 0;
}

static inline void gen_parse_v2_preprocessor_endif(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_endif));
	gen_pp_eval_stack_pop(&parser->pp.evals);
}

static inline int gen_parse_v2_preprocessor_else(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_else));

	if (gen_pp_eval_stack_peek(&parser->pp.evals))
	{
		gen_token_stream_v2_next(stream);
		gen_token_stream_v2_skip_pp_block(stream);
		return 1;
	}
	return 0;
}

static inline int gen_parse_v2_preprocessor_elif(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_elif));

	if (gen_pp_eval_stack_peek(&parser->pp.evals))
	{
		gen_token_stream_v2_next(stream);
		gen_token_stream_v2_skip_pp_block(stream);
		return 1;
	}
	return gen_parse_v2_preprocessor_conditional_statement(parser, stream);
}

static inline int gen_parse_v2_preprocessor_if(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_if));
	return gen_parse_v2_preprocessor_conditional_statement(parser, stream);
}

static inline int gen_parse_v2_preprocessor_ifdef(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_ifdef));
	gen_token_stream_v2_next(stream);
	const gen_pp_op result = gen_parse_v2_preprocessor_definition(parser, stream);
	if (!gen_pp_eval_stack_push(&parser->pp.evals, gen_pp_constant_as_boolean(result)))
	{
		gen_token_stream_v2_next(stream);
		gen_token_stream_v2_skip_pp_block(stream);
		return 1;
	}
	return 0;
}
static inline int gen_parse_v2_preprocessor_ifndef(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_ifndef));
	gen_token_stream_v2_next(stream);
	const gen_pp_op result = gen_parse_v2_preprocessor_definition(parser, stream);
	if (!gen_pp_eval_stack_push(&parser->pp.evals, !gen_pp_constant_as_boolean(result)))
	{
		gen_token_stream_v2_next(stream);
		gen_token_stream_v2_skip_pp_block(stream);
		return 1;
	}
	return 0;
}

static inline void gen_parse_v2_preprocessor_parameter_list(kll_allocator *a, gen_token_stream_v2 *s, gen_pp_parameter **o)
{
	const token rparen = make_token(token_category_punctuator_single, token_punctuator_single_rparen);
	if (token_is_not(*s->token, token_category_punctuator_single, token_punctuator_single_lparen))
	{
		return;
	}

	// Just in case
	*o = NULL;

	// 2,	3,		5,			7
	// 0,	1,		2,			3
	// ()	(...)	(x, y)		(x, y, z)
	// There is a mathematical formula for this!
	// (x - 1) / 2
	gen_token_segment *segment;
	const token       *end;
	if (gen_token_stream_v2_find(s, rparen, &segment, &end))
	{
		const fckc_size_t count = gen_token_stream_v2_distance(s, segment, end);

		*o = fck_dynarr_new(gen_pp_parameter, a, count);

		while (gen_token_stream_v2_next(s))
		{
			if (s->current == segment && s->token == end)
			{
				// Right paren, baby. We need to skip it
				gen_token_stream_v2_next(s);
				break;
			}
			if (token_of(*s->token, token_category_common))
			{
				const gen_pp_parameter parameter = {.source = *s->source, .token = *s->token};
				fck_dynarr_add(*o, parameter);
			}
			else if (token_is(*s->token, token_category_punctuator_multi, token_punctuator_multi_ellipsis))
			{
				const source_text source = source_text_from_literal("__VA_ARGS__");
				const token       tok    = make_token(token_category_preprocessor, token_preprocessor_va_args);

				const gen_pp_parameter parameter = {.source = source, .token = tok};
				fck_dynarr_add(*o, parameter);
			}
			// else if (token_is(*s->token, token_category_punctuator_single, token_punctuator_single_comma) ||
			//          token_is(*s->token, token_category_punctuator_single, token_punctuator_single_rparen))
			//{
			//	// Implicitly around, we just ignore it and assume that is the case!
			// }
		}
	}
}

static inline void gen_parse_v2_preprocessor_define(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_define));
	gen_token_stream_v2_next(stream);

	fck_assert(token_of(*stream->token, token_category_common));
	const source_text identifier = *stream->source;

	const int can_be_function_like = !common_token_has(*stream->token, token_common_has_post_space);
	gen_token_stream_v2_next(stream);

	gen_pp_parameter *parameters = NULL;

	if (can_be_function_like)
	{
		kll_allocator *allocator = kll_as_allocator(parser->gendb->lifetime);
		gen_parse_v2_preprocessor_parameter_list(allocator, stream, &parameters);
	}

	// Setup replacement list...
	gen_token_segment *bs = stream->current;
	const token       *bt = stream->token;
	if (bs && bt)
	{
		const token newline = make_token(token_category_punctuator_single, token_punctuator_single_newline);

		gen_token_segment *es = stream->current;
		const token       *et = stream->token;
		if (!gen_token_stream_v2_find(stream, newline, &es, &et))
		{
			// Maybe error... Later
			// Though, interestingly enough, we can handle it by treating the REST as the end
			// Let's just pray we can ingore it
			return;
		}

		fck_assert(bs == es && "UUuh, replacement list not on the same shit? What the fuck?");

		// Somewhere AROUND here... Shit gets fucked up???

		const fckc_size_t  offset = gen_token_segment_offset(bs, bt);
		const source_text *source = bs->source + offset;
		// I feel like using distance in this context might backfire...
		const fckc_size_t  count  = gen_token_stream_v2_distance(stream, es, et);

		gen_pp_define_v2 *define   = gen_pp_define_v2_set_add(&parser->pp.defines, identifier);
		// TODO: VERY IMPORTANT!! WE WANT TO MAKE SURE THAT the define is EXACTLY the same if we overwrite it, else it is error
		define->parameters         = parameters;
		define->replacement.count  = count;
		define->replacement.tokens = bt;
		define->replacement.source = source;

		// Jump to the end, which should be... ON new line
		gen_token_stream_v2_jump(stream, es, et);
		// Maybe also next-over newline since jump puts us ON newline, but maybe maintaining newline is healthy
		// gen_token_stream_v2_next(stream);
	}
}

static inline void gen_parse_v2_preprocessor_undef(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_preprocessor, token_preprocessor_undef));
	gen_token_stream_v2_next(stream);

	fck_assert(token_of(*stream->token, token_category_common));
	const source_text identifier = *stream->source;
	gen_token_stream_v2_next(stream);

	gen_pp_define_v2_set_remove(parser->pp.defines, identifier);

	const token newline = make_token(token_category_punctuator_single, token_punctuator_single_newline);
	gen_token_stream_v2_goto(stream, newline);
}

static void gen_parse_v2_preprocessor(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_of(*stream->token, token_category_preprocessor));

	const token needle = make_token(token_category_punctuator_single, token_punctuator_single_newline);

	int repeat;
	do
	{
		repeat = 0;
		switch (stream->token->type)
		{
		case token_preprocessor_include    : gen_parse_v2_preprocessor_include(parser, stream); break;
		case token_preprocessor_define     : gen_parse_v2_preprocessor_define(parser, stream); break;
		case token_preprocessor_undef      : gen_parse_v2_preprocessor_undef(parser, stream); break;
		case token_preprocessor_if         : repeat = gen_parse_v2_preprocessor_if(parser, stream); break;
		case token_preprocessor_elif       : repeat = gen_parse_v2_preprocessor_elif(parser, stream); break;
		case token_preprocessor_else       : repeat = gen_parse_v2_preprocessor_else(parser, stream); break;
		case token_preprocessor_ifdef      : repeat = gen_parse_v2_preprocessor_ifdef(parser, stream); break;
		case token_preprocessor_ifndef     : repeat = gen_parse_v2_preprocessor_ifndef(parser, stream); break;
		case token_preprocessor_endif      : gen_parse_v2_preprocessor_endif(parser, stream); break;
		case token_preprocessor_pragma     : gen_token_stream_v2_goto(stream, needle); break; // MEH
		case token_preprocessor_line       : gen_token_stream_v2_goto(stream, needle); break;
		case token_preprocessor_error      : gen_token_stream_v2_goto(stream, needle); break;
		case token_preprocessor_embed      : gen_token_stream_v2_goto(stream, needle); break;
		case token_preprocessor_elifdef    : gen_token_stream_v2_goto(stream, needle); break;
		case token_preprocessor_elifndef   : gen_token_stream_v2_goto(stream, needle); break;
		case token_preprocessor_defined    : fck_fail; break;
		case token_preprocessor_header_name: fck_fail; break;
		case token_preprocessor_va_args    : fck_fail; break;
		default                            : fck_fail; break;
		}
	} while (repeat);
}

static inline void gen_pp_define_v2_print(const gen_pp_define_v2 *define)
{
	printf("%.*s\t=>", to_int(define->identifier.len), source_text_get(&define->identifier));
	if (define->parameters)
	{
		printf("\tparameters=[");
		for (fckc_size_t index = 0; index < fck_dynarr_count(define->parameters); index++)
		{
			// Uuh... I think it HAS to be an identifier even... PUUUHH
			const gen_pp_parameter *parameter = define->parameters + index;
			printf("%.*s", to_int(parameter->source.len), source_text_get(&parameter->source));
		}
		printf("]");
	}
	{
		printf("\treplacement=[");
		for (fckc_size_t index = 0; index < define->replacement.count; index++)
		{
			const source_text *current = define->replacement.source + index;
			printf("%.*s", to_int(current->len), source_text_get(current));
		}
		printf("]");
	}
	printf("\n");
}

static inline void gen_pp_define_v2_set_print(gen_pp_define_v2_set *set)
{
	for (fckc_size_t index = 0; index < set->capacity; index++)
	{
		gen_pp_define_v2 *current = set->entries + index;
		if (current->hash != gen_pp_define_v2_hash_tombstone && current->hash != gen_pp_define_v2_hash_unused)
		{
			gen_pp_define_v2_print(current);
		}
	}
}

static gen_parse_flow_type gen_parse_v2_common(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_of(*stream->token, token_category_common));
	{
		// os->io->log(" %.*s", to_int(stream->source->len), source_text_get(stream->source));
		const source_text *identifier = stream->source;
		const fckc_size_t  result     = gen_pp_define_v2_set_find(parser->pp.defines, *identifier);
		if (result)
		{
			const gen_pp_define_v2 *define = parser->pp.defines->entries + result - 1;
			if (gen_pp_condition_v2_expand(parser, stream, define))
			{
				return gen_parse_flow_continue;
			}
		}
	}
	return gen_parse_flow_break;
}

static inline void gen_parse_v2_punctuator_single_hash(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_hash));
	gen_token_stream_v2_next(stream);

	const source_text lhs = source_text_from_literal("\"");
	const source_text rhs = source_text_from_literal("\"");

	const struct token_soa *soa = gen_tokenise_encapsulate(parser->gendb->lifetime, lhs, *stream->source, rhs);
	const source_text      *source;
	const token            *tokens;
	const fckc_size_t       count = token_soa_split_const(soa, &source, &tokens);
	gen_token_stream_v2_push(stream, stream->current->identifier, source, tokens, count);
}

static void gen_parse_v2_punctuator_single(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_of(*stream->token, token_category_punctuator_single));
	const token_punctuator_single_type type = (token_punctuator_single_type)stream->token->type;
	switch (type)
	{
	case token_punctuator_single_hash: gen_parse_v2_punctuator_single_hash(parser, stream); break;
	default                          : break;
	}
}
static void gen_parse_v2_punctuator_multi(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_of(*stream->token, token_category_punctuator_multi));
}

static void gen_parse_v2_keyword_standard_struct(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_is(*stream->token, token_category_keyword_standard, token_keyword_standard_struct));
	gen_token_stream_v2_next(stream);

	const source_text *identifier = NULL;
	if ((token_of(*stream->token, token_category_common)))
	{
		identifier = stream->source;
		gen_token_stream_v2_next(stream);
	}
	if ((token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_lbrace)))
	{
		// Deal with body... TODO!
		// WE need to reutilise the depth algo!
		// { depth + 1
		// } depth - 1
		// ; if depth == 0 we are done (or -1, depends how we start)
	}
	if (token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_lparen))
	{
	}
	if (token_is(*stream->token, token_category_punctuator_single, token_punctuator_single_semicolon))
	{
	}
	return;
	fck_fail;
}

static void gen_parse_v2_keyword_standard(gen_parser_v2 *parser, gen_token_stream_v2 *stream)
{
	fck_assert(token_of(*stream->token, token_category_keyword_standard));
	const token_keyword_standard_type type = (token_keyword_standard_type)stream->token->type;
	switch (type)
	{
	case token_keyword_standard_struct  : gen_parse_v2_keyword_standard_struct(parser, stream); break;
	case token_keyword_standard_auto    :
	case token_keyword_standard_break   :
	case token_keyword_standard_case    :
	case token_keyword_standard_char    :
	case token_keyword_standard_const   :
	case token_keyword_standard_continue:
	case token_keyword_standard_default :
	case token_keyword_standard_do      :
	case token_keyword_standard_double  :
	case token_keyword_standard_else    :
	case token_keyword_standard_enum    :
	case token_keyword_standard_extern  :
	case token_keyword_standard_float   :
	case token_keyword_standard_for     :
	case token_keyword_standard_goto    :
	case token_keyword_standard_if      :
	case token_keyword_standard_int     :
	case token_keyword_standard_long    :
	case token_keyword_standard_register:
	case token_keyword_standard_return  :
	case token_keyword_standard_short   :
	case token_keyword_standard_signed  :
	case token_keyword_standard_sizeof  :
	case token_keyword_standard_static  :
	case token_keyword_standard_switch  :
	case token_keyword_standard_typedef :
	case token_keyword_standard_union   :
	case token_keyword_standard_unsigned:
	case token_keyword_standard_void    :
	case token_keyword_standard_volatile:
	case token_keyword_standard_while   :
	case token_keyword_standard_count   : break;
	}
}

#define gen_parser_select_flow(value)                                                                                                      \
	if ((value) == gen_parse_flow_continue)                                                                                                \
		continue;                                                                                                                          \
	else                                                                                                                                   \
		break;

int gen_parse_v2(struct gen_database *gendb, const struct gen_entry *entry)
{
	kll_allocator    *allocator = kll_as_allocator(gendb->lifetime);
	struct token_soa *result    = token_soa_new(allocator, 512);

	gen_parser_v2 parser = gen_parser_v2_create(gendb);

	gen_token_stream_v2 stream = gen_token_stream_v2_create(gendb, entry->name, entry->soa);
	while (gen_token_stream_v2_next(&stream))
	{
		{
			// TODO: Maybe we can track if we are in preprocessor realm or not, meh! :D
			const gen_parse_result result = gen_pp_condition_v2_maybe_concat(&parser, &stream);
			if (result == gen_parse_true)
			{
				continue;
			}
		}
		switch (stream.token->category)
		{
		case token_category_preprocessor     : gen_parse_v2_preprocessor(&parser, &stream); continue;
		case token_category_common           : gen_parser_select_flow(gen_parse_v2_common(&parser, &stream));
		case token_category_punctuator_single: gen_parse_v2_punctuator_single(&parser, &stream); break;
		case token_category_punctuator_multi : gen_parse_v2_punctuator_multi(&parser, &stream); break;
		case token_category_keyword_standard : gen_parse_v2_keyword_standard(&parser, &stream); break;
		case token_category_constant         : break;
		case token_category_keyword_extended : break;
		case token_category_invalid          : fck_fail; break;
		}
		token_soa_add(allocator, &result, stream.source, stream.token);
	}

	// gen_pp_define_v2_set_print(parser.pp.defines);
	// tokens_print(result);

	gen_parser_v2_destroy(&parser);

	return 0;
}
