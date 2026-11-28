/* Host emulation of the SPU intrinsics used by the b35 vector blit, for the
   host tests only (ports/ps3/spu/test_blit_filter.c). The SPU build uses the
   real <spu_intrinsics.h>; this header provides the same names with GCC
   vector extensions so the extracted vector functions compile and run on
   the host, where they are checked against the scalar ones. NOT a general
   SPU emulation — only the operations the blit uses. */

#ifndef SPU_EMU_H
#define SPU_EMU_H

#include <stdint.h>
#include <string.h>

typedef uint32_t vec_uint4 __attribute__((vector_size(16)));
typedef int32_t vec_int4 __attribute__((vector_size(16)));
typedef uint8_t vec_uchar16 __attribute__((vector_size(16)));
typedef float vec_float4 __attribute__((vector_size(16)));

static inline vec_uint4 spu_rlmask(vec_uint4 a, int n)
{
	/* rotate left by n (n may be negative = rotate right). */
	if (n == 0)
		return a;
	if (n > 0)
		return (a << n) | (a >> (32 - n));
	{
		int k = -n;

		return (a >> k) | (a << (32 - k));
	}
}

static inline vec_uint4 spu_sr(vec_uint4 a, vec_uint4 b) { return a >> b; }
static inline vec_uint4 spu_sl(vec_uint4 a, vec_uint4 b) { return a << b; }
static inline vec_uint4 spu_and(vec_uint4 a, vec_uint4 b) { return a & b; }
static inline vec_uint4 spu_or(vec_uint4 a, vec_uint4 b) { return a | b; }

/* add/sub are overloaded in the real header (vec_int4, vec_uint4 and
   vec_float4); the emulation dispatches on the argument type. */
static inline vec_uint4 spu_add_u(vec_uint4 a, vec_uint4 b) { return a + b; }
static inline vec_int4 spu_add_i(vec_int4 a, vec_int4 b) { return a + b; }
static inline vec_float4 spu_add_f(vec_float4 a, vec_float4 b) { return a + b; }
static inline vec_uint4 spu_sub_u(vec_uint4 a, vec_uint4 b) { return a - b; }
static inline vec_int4 spu_sub_i(vec_int4 a, vec_int4 b) { return a - b; }
static inline vec_float4 spu_sub_f(vec_float4 a, vec_float4 b) { return a - b; }

#define spu_add(a, b) _Generic((a), \
	vec_int4: spu_add_i, \
	vec_uint4: spu_add_u, \
	vec_float4: spu_add_f)(a, b)
#define spu_sub(a, b) _Generic((a), \
	vec_int4: spu_sub_i, \
	vec_uint4: spu_sub_u, \
	vec_float4: spu_sub_f)(a, b)

/* float converts and multiply-add (the b35 vector lerp is float). convtf
   scales by 2^-imm; convts truncates toward zero. NOTE: a plain cast
   between GCC vector types is a BITWISE reinterpretation, not a value
   conversion — __builtin_convertvector is the element-wise conversion. */
static inline vec_float4 spu_convtf(vec_int4 a, int imm)
{
	return __builtin_convertvector(a, vec_float4) * (1.0f / (float)(1 << imm));
}

static inline vec_int4 spu_convts(vec_float4 a, int imm)
{
	(void)imm;
	return __builtin_convertvector(a, vec_int4);
}

static inline vec_float4 spu_madd(vec_float4 a, vec_float4 b, vec_float4 c)
{
	return a * b + c;
}

/* multiply the LOW 16 bits of each lane (the SPU's mpy). The real header
   takes vec_int4 only, so the emulation matches that; the channels are
   5-bit and the weights 8-bit, so the products fit in 32 bits. (The b35
   vector lerp is float and does not use this — it stays for completeness.) */
static inline vec_int4 spu_mule(vec_int4 a, vec_int4 b)
{
	vec_uint4 au = (vec_uint4)a & 0xffffu;
	vec_uint4 bu = (vec_uint4)b & 0xffffu;

	return (vec_int4)(au * bu);
}

static inline vec_uint4 spu_splats_u(unsigned int x)
{
	return (vec_uint4){ x, x, x, x };
}

static inline vec_int4 spu_splats_i(int x)
{
	return (vec_int4){ x, x, x, x };
}

static inline vec_float4 spu_splats_f(float x)
{
	return (vec_float4){ x, x, x, x };
}

#define spu_splats(x) _Generic((x), \
	int: spu_splats_i, \
	unsigned int: spu_splats_u, \
	float: spu_splats_f, \
	default: spu_splats_i)(x)

/* byte shuffle: out[i] = (a|b)[pat[i]] (pat 0..15 = a, 16..31 = b). */
static inline vec_uint4 spu_shuffle(vec_uint4 a, vec_uint4 b, vec_uchar16 pat)
{
	uint8_t ab[32];
	uint8_t out[16];
	vec_uint4 r;
	int i;

	memcpy(ab, &a, 16);
	memcpy(ab + 16, &b, 16);
	for (i = 0; i < 16; i++)
		out[i] = ab[pat[i]];
	memcpy(&r, out, 16);
	return r;
}

static inline uint32_t spu_extract(vec_uint4 a, int i) { return a[i]; }

#endif /* SPU_EMU_H */
