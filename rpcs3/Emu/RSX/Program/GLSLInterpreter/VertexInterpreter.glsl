R"(

// Program outputs
layout(location=0) out vec4 dest[16];

#define RSX_SCA_OPCODE_NOP 0x00 // No-Operation
#define RSX_SCA_OPCODE_MOV 0x01 // Move (copy)
#define RSX_SCA_OPCODE_RCP 0x02 // Reciprocal
#define RSX_SCA_OPCODE_RCC 0x03 // Reciprocal clamped
#define RSX_SCA_OPCODE_RSQ 0x04 // Reciprocal square root
#define RSX_SCA_OPCODE_EXP 0x05 // Exponential base 2 (low-precision)
#define RSX_SCA_OPCODE_LOG 0x06 // Logarithm base 2 (low-precision)
#define RSX_SCA_OPCODE_LIT 0x07 // Lighting calculation
#define RSX_SCA_OPCODE_BRA 0x08 // Branch
#define RSX_SCA_OPCODE_BRI 0x09 // Branch by CC register
#define RSX_SCA_OPCODE_CAL 0x0a // Subroutine call
#define RSX_SCA_OPCODE_CLI 0x0b // Subroutine call by CC register
#define RSX_SCA_OPCODE_RET 0x0c // Return from subroutine
#define RSX_SCA_OPCODE_LG2 0x0d // Logarithm base 2
#define RSX_SCA_OPCODE_EX2 0x0e // Exponential base 2
#define RSX_SCA_OPCODE_SIN 0x0f // Sine function
#define RSX_SCA_OPCODE_COS 0x10 // Cosine function
#define RSX_SCA_OPCODE_BRB 0x11 // Branch by Boolean constant
#define RSX_SCA_OPCODE_CLB 0x12 // Subroutine call by Boolean constant
#define RSX_SCA_OPCODE_PSH 0x13 // Push onto stack
#define RSX_SCA_OPCODE_POP 0x14 // Pop from stack
#define RSX_VEC_OPCODE_NOP 0x00 // No-Operation
#define RSX_VEC_OPCODE_MOV 0x01 // Move
#define RSX_VEC_OPCODE_MUL 0x02 // Multiply
#define RSX_VEC_OPCODE_ADD 0x03 // Addition
#define RSX_VEC_OPCODE_MAD 0x04 // Multiply-Add
#define RSX_VEC_OPCODE_DP3 0x05 // 3-component Dot Product
#define RSX_VEC_OPCODE_DPH 0x06 // Homogeneous Dot Product
#define RSX_VEC_OPCODE_DP4 0x07 // 4-component Dot Product
#define RSX_VEC_OPCODE_DST 0x08 // Calculate distance vector
#define RSX_VEC_OPCODE_MIN 0x09 // Minimum
#define RSX_VEC_OPCODE_MAX 0x0a // Maximum
#define RSX_VEC_OPCODE_SLT 0x0b // Set-If-LessThan
#define RSX_VEC_OPCODE_SGE 0x0c // Set-If-GreaterEqual
#define RSX_VEC_OPCODE_ARL 0x0d // Load to address register (round down)
#define RSX_VEC_OPCODE_FRC 0x0e // Extract fractional part (fraction)
#define RSX_VEC_OPCODE_FLR 0x0f // Round down (floor)
#define RSX_VEC_OPCODE_SEQ 0x10 // Set-If-Equal
#define RSX_VEC_OPCODE_SFL 0x11 // Set-If-False
#define RSX_VEC_OPCODE_SGT 0x12 // Set-If-GreaterThan
#define RSX_VEC_OPCODE_SLE 0x13 // Set-If-LessEqual
#define RSX_VEC_OPCODE_SNE 0x14 // Set-If-NotEqual
#define RSX_VEC_OPCODE_STR 0x15 // Set-If-True
#define RSX_VEC_OPCODE_SSG 0x16 // Convert positive values to 1 and negative values to -1
#define RSX_VEC_OPCODE_TXL 0x19 // Texture fetch

#define RSX_VP_REGISTER_TYPE_TEMP      1
#define RSX_VP_REGISTER_TYPE_INPUT     2
#define RSX_VP_REGISTER_TYPE_CONSTANT  3

#define EXEC_LT 1
#define EXEC_EQ 2
#define EXEC_GT 4

#define GET_BITS bitfieldExtract
#define TEST_BIT(word, bit) (GET_BITS(word, bit, 1) != 0)

#define reg_mov(d, s, m) d = mix(d, s, m)

#define MAX_STACK_DEPTH 8

struct D0
{
    uint addr_swz;
    uvec4 swizzle;
    uint cond;
    bool cond_test_enable;
    bool cond_update_enable_0;
    uint dst_tmp;
    uint addr_reg_sel_1;
    uint cond_reg_sel_1;
    bool saturate;
    bool index_input;
    bool cond_update_enable_1;
    bool vec_result;
};

struct D1
{
	uint input_src;
	uint const_src;
	uint vec_opcode;
	uint sca_opcode;
};

struct D2
{
	uint tex_num;
};

struct D3
{
	bool end;
	bool index_const;
	uint dst;
	uint sca_dst_tmp;
	bvec4 vec_mask;
	bvec4 sca_mask;
};

struct SRC
{
    uint reg_type;
    uint tmp_src;
    uvec4 swizzle;
    bool neg;
	bool abs;
};

D0 unpack_D0(const in uint packed_value)
{
	D0 result;

	result.addr_swz = GET_BITS(packed_value, 0, 2);
	result.swizzle.w = GET_BITS(packed_value, 2, 2);
	result.swizzle.z = GET_BITS(packed_value, 4, 2);
	result.swizzle.y = GET_BITS(packed_value, 6, 2);
	result.swizzle.x = GET_BITS(packed_value, 8, 2);
	result.cond = GET_BITS(packed_value, 10, 3);
	result.cond_test_enable = TEST_BIT(packed_value, 13);
	result.cond_update_enable_0 = TEST_BIT(packed_value, 14);
	result.dst_tmp = GET_BITS(packed_value, 15, 6);
	result.addr_reg_sel_1 = GET_BITS(packed_value, 24, 1);
	result.cond_reg_sel_1 = GET_BITS(packed_value, 25, 1);
	result.saturate = TEST_BIT(packed_value, 26);
	result.index_input = TEST_BIT(packed_value, 27);
	result.cond_update_enable_1 = TEST_BIT(packed_value, 29);
	result.vec_result = TEST_BIT(packed_value, 30);
	return result;
}

D1 unpack_D1(const in uint packed_value)
{
	D1 result;

	result.input_src = GET_BITS(packed_value, 8, 4);
	result.const_src = GET_BITS(packed_value, 12, 10);
	result.vec_opcode = GET_BITS(packed_value, 22, 5);
	result.sca_opcode = GET_BITS(packed_value, 27, 5);
	return result;
}

D2 unpack_D2(const in uint packed_value)
{
	D2 result;

	result.tex_num = GET_BITS(packed_value, 8, 2);
	return result;
}

D3 unpack_D3(const in uint packed_value)
{
	D3 result;

	result.end = TEST_BIT(packed_value, 0);
	result.index_const = TEST_BIT(packed_value, 1);
	result.dst = GET_BITS(packed_value, 2, 5);
	result.sca_dst_tmp = GET_BITS(packed_value, 7, 6);
	result.vec_mask.w = TEST_BIT(packed_value, 13);
	result.vec_mask.z = TEST_BIT(packed_value, 14);
	result.vec_mask.y = TEST_BIT(packed_value, 15);
	result.vec_mask.x = TEST_BIT(packed_value, 16);
	result.sca_mask.w = TEST_BIT(packed_value, 17);
	result.sca_mask.z = TEST_BIT(packed_value, 18);
	result.sca_mask.y = TEST_BIT(packed_value, 19);
	result.sca_mask.x = TEST_BIT(packed_value, 20);
	return result;
}

bool attribute_enabled(const in uint mask)
{
	return (output_mask & mask) != 0;
}

vec4 shuffle(const in vec4 value, const in uvec4 swz)
{
	vec4 result;
	result.x = ref(value, swz.x);
	result.y = ref(value, swz.y);
	result.z = ref(value, swz.z);
	result.w = ref(value, swz.w);
	return result;
}

vec4 _distance(const in vec4 a, const in vec4 b)
{
	// Old-school distance vector
	return vec4(1., a.y * b.y, a.z, b.w);
}

bvec4 test_cond(const in vec4 cond, const in uint mode)
{
	switch (mode)
	{
	case EXEC_GT | EXEC_EQ | EXEC_LT:
		return bvec4(true);
	case EXEC_GT | EXEC_EQ:
		return greaterThanEqual(cond, vec4(0.));
	case EXEC_LT | EXEC_EQ:
		return lessThanEqual(cond, vec4(0.));
	case EXEC_LT | EXEC_GT:
		return notEqual(cond, vec4(0.));
	case EXEC_GT:
		return greaterThan(cond, vec4(0.));
	case EXEC_LT:
		return lessThan(cond, vec4(0.));
	case EXEC_EQ:
		return equal(cond, vec4(0.));
	default:
		return bvec4(false);
	}
}

// Local registers
uvec4 instr;
// Plain variables and not arrays: on Xbox an array the shader indexes can read back as zero
vec4 tr0, tr1, tr2, tr3, tr4, tr5, tr6, tr7, tr8, tr9, tr10, tr11, tr12, tr13, tr14, tr15, tr16, tr17, tr18, tr19, tr20, tr21, tr22, tr23, tr24, tr25, tr26, tr27, tr28, tr29, tr30, tr31;
vec4 vo0, vo1, vo2, vo3, vo4, vo5, vo6, vo7, vo8, vo9, vo10, vo11, vo12, vo13, vo14, vo15;
ivec4 a0 = ivec4(0), a1 = ivec4(0);
vec4 cc0 = vec4(0), cc1 = vec4(0);

vec4 get_temp(const in uint index)
{
	vec4 result = vec4(0.);
	switch (index >> 2u)
	{
	case 0u: switch (index & 3u) { case 0u: result = tr0; break; case 1u: result = tr1; break; case 2u: result = tr2; break; case 3u: result = tr3; break; } break;
	case 1u: switch (index & 3u) { case 0u: result = tr4; break; case 1u: result = tr5; break; case 2u: result = tr6; break; case 3u: result = tr7; break; } break;
	case 2u: switch (index & 3u) { case 0u: result = tr8; break; case 1u: result = tr9; break; case 2u: result = tr10; break; case 3u: result = tr11; break; } break;
	case 3u: switch (index & 3u) { case 0u: result = tr12; break; case 1u: result = tr13; break; case 2u: result = tr14; break; case 3u: result = tr15; break; } break;
	case 4u: switch (index & 3u) { case 0u: result = tr16; break; case 1u: result = tr17; break; case 2u: result = tr18; break; case 3u: result = tr19; break; } break;
	case 5u: switch (index & 3u) { case 0u: result = tr20; break; case 1u: result = tr21; break; case 2u: result = tr22; break; case 3u: result = tr23; break; } break;
	case 6u: switch (index & 3u) { case 0u: result = tr24; break; case 1u: result = tr25; break; case 2u: result = tr26; break; case 3u: result = tr27; break; } break;
	case 7u: switch (index & 3u) { case 0u: result = tr28; break; case 1u: result = tr29; break; case 2u: result = tr30; break; case 3u: result = tr31; break; } break;
	}
	return result;
}

void set_temp(const in uint index, const in vec4 value)
{
	switch (index >> 2u)
	{
	case 0u: switch (index & 3u) { case 0u: tr0 = value; break; case 1u: tr1 = value; break; case 2u: tr2 = value; break; case 3u: tr3 = value; break; } break;
	case 1u: switch (index & 3u) { case 0u: tr4 = value; break; case 1u: tr5 = value; break; case 2u: tr6 = value; break; case 3u: tr7 = value; break; } break;
	case 2u: switch (index & 3u) { case 0u: tr8 = value; break; case 1u: tr9 = value; break; case 2u: tr10 = value; break; case 3u: tr11 = value; break; } break;
	case 3u: switch (index & 3u) { case 0u: tr12 = value; break; case 1u: tr13 = value; break; case 2u: tr14 = value; break; case 3u: tr15 = value; break; } break;
	case 4u: switch (index & 3u) { case 0u: tr16 = value; break; case 1u: tr17 = value; break; case 2u: tr18 = value; break; case 3u: tr19 = value; break; } break;
	case 5u: switch (index & 3u) { case 0u: tr20 = value; break; case 1u: tr21 = value; break; case 2u: tr22 = value; break; case 3u: tr23 = value; break; } break;
	case 6u: switch (index & 3u) { case 0u: tr24 = value; break; case 1u: tr25 = value; break; case 2u: tr26 = value; break; case 3u: tr27 = value; break; } break;
	case 7u: switch (index & 3u) { case 0u: tr28 = value; break; case 1u: tr29 = value; break; case 2u: tr30 = value; break; case 3u: tr31 = value; break; } break;
	}
}

vec4 get_out(const in uint index)
{
	vec4 result = vec4(0.);
	switch (index >> 2u)
	{
	case 0u: switch (index & 3u) { case 0u: result = vo0; break; case 1u: result = vo1; break; case 2u: result = vo2; break; case 3u: result = vo3; break; } break;
	case 1u: switch (index & 3u) { case 0u: result = vo4; break; case 1u: result = vo5; break; case 2u: result = vo6; break; case 3u: result = vo7; break; } break;
	case 2u: switch (index & 3u) { case 0u: result = vo8; break; case 1u: result = vo9; break; case 2u: result = vo10; break; case 3u: result = vo11; break; } break;
	case 3u: switch (index & 3u) { case 0u: result = vo12; break; case 1u: result = vo13; break; case 2u: result = vo14; break; case 3u: result = vo15; break; } break;
	}
	return result;
}

void set_out(const in uint index, const in vec4 value)
{
	switch (index >> 2u)
	{
	case 0u: switch (index & 3u) { case 0u: vo0 = value; break; case 1u: vo1 = value; break; case 2u: vo2 = value; break; case 3u: vo3 = value; break; } break;
	case 1u: switch (index & 3u) { case 0u: vo4 = value; break; case 1u: vo5 = value; break; case 2u: vo6 = value; break; case 3u: vo7 = value; break; } break;
	case 2u: switch (index & 3u) { case 0u: vo8 = value; break; case 1u: vo9 = value; break; case 2u: vo10 = value; break; case 3u: vo11 = value; break; } break;
	case 3u: switch (index & 3u) { case 0u: vo12 = value; break; case 1u: vo13 = value; break; case 2u: vo14 = value; break; case 3u: vo15 = value; break; } break;
	}
}

D0 d0;
D1 d1;
D2 d2;
D3 d3;

)"

R"(
vec4 get_cond()
{
	return shuffle(d0.cond_reg_sel_1 == 0u ? cc0 : cc1, d0.swizzle);
}

void write_sca(in vec4 value)
{
	if (d0.saturate)
	{
		value = clamp(value, 0, 1);
	}

	const bool write_out_reg = !d0.vec_result;
	const bool write_gpr_reg = d3.sca_dst_tmp != 0x3f;

	// NOTE: SCA does not support double register writes.
	if (write_gpr_reg)
	{
		// Write to GPR. Most likely scenario.
		set_temp(d3.sca_dst_tmp, select(get_temp(d3.sca_dst_tmp), value, d3.sca_mask));
		return;
	}

	if (write_out_reg)
	{
		if (d3.dst < 16)
		{
			set_out(d3.dst, select(get_out(d3.dst), value, d3.sca_mask));
		}

		return;
	}

	// Not writing to temp or out register. Update CC
	if (d0.cond_reg_sel_1 == 0u) { reg_mov(cc0, value, d3.sca_mask); }
	else { reg_mov(cc1, value, d3.sca_mask); }
}

void write_vec(in vec4 value)
{
	if (d0.saturate)
	{
		value = clamp(value, 0, 1);
	}

	bvec4 write_mask = d3.vec_mask;
	if (d0.cond_test_enable)
	{
		const bvec4 mask = test_cond(get_cond(), d0.cond);
		write_mask = bvec4(uvec4(write_mask) & uvec4(mask));
	}

	if (d0.dst_tmp != 0x3f)
	{
		// GPR write
		set_temp(d0.dst_tmp, select(get_temp(d0.dst_tmp), value, write_mask));

		if (!d0.vec_result)
		{
			return;
		}

		// Fallthrough - VEC engine allows double write to one output register and one GPR
	}

	if (d0.vec_result)
	{
		if (d3.dst < 16)
		{
			set_out(d3.dst, select(get_out(d3.dst), value, write_mask));
		}

		return;
	}

	// Writes to neither GPR nor OUT reg. Update CC
	if (d0.cond_reg_sel_1 == 0u) { reg_mov(cc0, value, write_mask); }
	else { reg_mov(cc1, value, write_mask); }

}

void write_output(const in int oid, const in int mask_bit)
{
	if (!attribute_enabled(1 << mask_bit))
	{
		set_out(uint(oid), vec4(0., 0., 0., 1.));
	}
}

// Cannot dynamically index into the gl_ClipDistance array without causing problems due to it's unknown size
#define write_clip_distance(plane, mask_bit, test, value)\
	if (test && attribute_enabled(1 << mask_bit))\
		gl_ClipDistance[plane] = value;\
	else\
		gl_ClipDistance[plane] = 0.5f;\

ivec4 read_addr_reg()
{
	return d0.addr_reg_sel_1 == 0u ? a0 : a1;
}

int branch_addr()
{
	const uint addr_2 = GET_BITS(instr.x, 23, 1);        // Allows indexing beyond 512 instructions. Some games push upto 544 instructions on CEX firmware.
	const uint addr_1 = GET_BITS(instr.z, 0, 6);
	const uint addr_0 = GET_BITS(instr.w, 29, 3);
	return int((addr_2 << 9) + (addr_1 << 3) + addr_0);  // NOTE: Encoded jump addresses are already rebased by the VP analyser pass.
}

bool static_branch()
{
	uint mask = (1 << GET_BITS(instr.w, 23, 5));
	bool cond = TEST_BIT(instr.w, 28);
	bool actual = (transform_branch_bits & mask) != 0;

	return (cond == actual);
}

bool dynamic_branch()
{
	if (d0.cond == (EXEC_LT | EXEC_GT | EXEC_EQ)) return true;
	if (d0.cond == 0) return false;

	return any(test_cond(get_cond(), d0.cond));
})"

R"(

// The one vertex input this instruction can read
vec4 instr_input;

vec4 read_src(const in int index)
{
	uint src;
	vec4 value;
	bool do_abs = false;

	switch (index)
	{
	case 0:
		src = (GET_BITS(instr.y, 0, 8) << 9) | GET_BITS(instr.z, 23, 9);
		do_abs = TEST_BIT(instr.x, 21);
		break;
	case 1:
		src = GET_BITS(instr.z, 6, 17);
		do_abs = TEST_BIT(instr.x, 22);
		break;
	case 2:
		src = (GET_BITS(instr.z, 0, 6) << 11) | GET_BITS(instr.w, 21, 11);
		do_abs = TEST_BIT(instr.x, 23);
		break;
	}

	uint reg_type = GET_BITS(src, 0, 2);
	uint tmp_src = GET_BITS(src, 2, 6);

	switch (reg_type)
	{
	case RSX_VP_REGISTER_TYPE_TEMP:
		value = get_temp(tmp_src);
		break;

	case RSX_VP_REGISTER_TYPE_INPUT:
		value = instr_input;
		break;

	case RSX_VP_REGISTER_TYPE_CONSTANT:
		uint const_id = d1.const_src;
		if (d3.index_const)
		{
			const_id = (const_id + ref(read_addr_reg(), d0.addr_swz)) & 511;
		}

		if (d3.index_const || const_id < 468)
		{
			value = _fetch_constant(const_id);
		}
		else
		{
			value = vec4(0.f);
		}
		break;
	}

	if (GET_BITS(src, 8, 8) != 0x1B)
	{
		uvec4 swz = uvec4(
			GET_BITS(src, 14, 2),
			GET_BITS(src, 12, 2),
			GET_BITS(src, 10, 2),
			GET_BITS(src, 8, 2)
		);

		value = shuffle(value, swz);
	}

	if (do_abs)
	{
		value = abs(value);
	}

	if (TEST_BIT(src, 16))
	{
		value = -value;
	}

	return value;
}

void main()
{
	// Initialize output registers
	vo0 = vo1 = vo2 = vo3 = vo4 = vo5 = vo6 = vo7 = vo8 = vo9 = vo10 = vo11 = vo12 = vo13 = vo14 = vo15 = vec4(0., 0., 0., 1.);
	tr0 = tr1 = tr2 = tr3 = tr4 = tr5 = tr6 = tr7 = tr8 = tr9 = tr10 = tr11 = tr12 = tr13 = tr14 = tr15 = tr16 = tr17 = tr18 = tr19 = tr20 = tr21 = tr22 = tr23 = tr24 = tr25 = tr26 = tr27 = tr28 = tr29 = tr30 = tr31 = vec4(0.);

	ivec4 calls0 = ivec4(0), calls1 = ivec4(0); // The newest in calls0.x; not indexed either
	int stack_ptr = 0;
	int current_instruction = int(entry - base_address);

	d3.end = false;

	// A program that never ends would hang the GPU
	int steps_left = 2048;

	while (current_instruction >= 0 && current_instruction < 544 && steps_left > 0) // NOTE: CEX can hold upto 544 instructions
	{
		steps_left--;

		if (d3.end)
		{
			break;
		}

		instr = vp_instructions[current_instruction];
		current_instruction++;

		d0 = unpack_D0(instr.x);
		d1 = unpack_D1(instr.y);
		d2 = unpack_D2(instr.z);
		d3 = unpack_D3(instr.w);

		uint vec_opcode = d1.vec_opcode;
		uint sca_opcode = d1.sca_opcode;

		if (d0.cond_test_enable && d0.cond == 0)
		{
			vec_opcode = RSX_VEC_OPCODE_NOP;
			sca_opcode = RSX_SCA_OPCODE_NOP;
		}

		// Every source is read in one place only: inlined into each opcode below, the vertex fetch made this shader take
		// half a minute to compile. Both units read their sources before either of them writes.
		const bvec3 src_is_input = equal(
			uvec3(GET_BITS(instr.z, 23, 2), GET_BITS(instr.z, 6, 2), GET_BITS(instr.w, 21, 2)),
			uvec3(RSX_VP_REGISTER_TYPE_INPUT));
		instr_input = any(src_is_input) ? read_location(int(d1.input_src)) : vec4(0.);

		vec4 src0 = vec4(0.);
		vec4 src1 = vec4(0.);
		vec4 src2 = vec4(0.);

		if (vec_opcode != RSX_VEC_OPCODE_NOP)
		{
			src0 = read_src(0);
			src1 = read_src(1);
		}

		if (sca_opcode != RSX_SCA_OPCODE_NOP || vec_opcode == RSX_VEC_OPCODE_ADD || vec_opcode == RSX_VEC_OPCODE_MAD)
		{
			src2 = read_src(2);
		}

		if (vec_opcode == RSX_VEC_OPCODE_ARL)
		{
			if ((d0.dst_tmp & 1u) == 0u) a0 = ivec4(src0); else a1 = ivec4(src0);
		}
		else if (vec_opcode != RSX_VEC_OPCODE_NOP)
		{
			vec4 value = src0;
			switch (vec_opcode)
			{
			case RSX_VEC_OPCODE_MOV: break;
			case RSX_VEC_OPCODE_MUL: value *= src1; break;
			case RSX_VEC_OPCODE_ADD: value += src2; break;
			case RSX_VEC_OPCODE_MAD: value = fma(value, src1, src2); break;
			case RSX_VEC_OPCODE_DP3: value = vec4(dot(value.xyz, src1.xyz)); break;
			case RSX_VEC_OPCODE_DPH: value = vec4(dot(vec4(value.xyz, 1.0), src1)); break;
			case RSX_VEC_OPCODE_DP4: value = vec4(dot(value, src1)); break;
			case RSX_VEC_OPCODE_DST: value = _distance(value, src1); break;
			case RSX_VEC_OPCODE_MIN: value = min(value, src1); break;
			case RSX_VEC_OPCODE_MAX: value = max(value, src1); break;
			case RSX_VEC_OPCODE_SLT: value = vec4(lessThan(value, src1)); break;
			case RSX_VEC_OPCODE_SGE: value = vec4(greaterThanEqual(value, src1)); break;
			case RSX_VEC_OPCODE_FRC: value = fract(value); break;
			case RSX_VEC_OPCODE_FLR: value = floor(value); break;
			case RSX_VEC_OPCODE_SEQ: value = vec4(equal(value, src1)); break;
			case RSX_VEC_OPCODE_SFL: value = vec4(0); break;
			case RSX_VEC_OPCODE_SGT: value = vec4(greaterThan(value, src1)); break;
			case RSX_VEC_OPCODE_SLE: value = vec4(lessThanEqual(value, src1)); break;
			case RSX_VEC_OPCODE_SNE: value = vec4(notEqual(value, src1)); break;
			case RSX_VEC_OPCODE_STR: value = vec4(1); break;
			case RSX_VEC_OPCODE_SSG: value = sign(value); break;
			}

			write_vec(value);
		}

		if (sca_opcode == RSX_SCA_OPCODE_LIT)
		{
			// Ridiculously hacky instruction. It is a vector opcode, not scalar
			// TODO: More HWTEST
			write_sca(_builtin_lit(src2));
		}
		else if (sca_opcode != RSX_SCA_OPCODE_NOP)
		{
			float value = src2.x;
			switch (sca_opcode)
			{
			case RSX_SCA_OPCODE_MOV: break;
			case RSX_SCA_OPCODE_RCP: value = 1.0 / value; break;
			case RSX_SCA_OPCODE_RCC: value = clamp(1.0 / value, 5.42101e-20, 1.884467e19);  break;
			case RSX_SCA_OPCODE_RSQ: value = 1.0 / sqrt(max(value, 0.0000000001)); break;
			case RSX_SCA_OPCODE_EXP: value = exp(value); break;
			case RSX_SCA_OPCODE_LOG: value = log(value); break;
			case RSX_SCA_OPCODE_LG2: value = log2(value); break;
			case RSX_SCA_OPCODE_EX2: value = exp2(value); break;
			case RSX_SCA_OPCODE_SIN: value = sin(value); break;
			case RSX_SCA_OPCODE_COS: value = cos(value); break;

			case RSX_SCA_OPCODE_BRA:
				// Jump by address register
				if (dynamic_branch()) current_instruction = int(read_addr_reg().x - base_address);
				continue;
			case RSX_SCA_OPCODE_BRI:
				// Jump immediate
				if (dynamic_branch()) current_instruction = branch_addr();
				continue;
			case RSX_SCA_OPCODE_CAL:
				// Call immediate
				if (dynamic_branch())
				{
					if (stack_ptr == MAX_STACK_DEPTH) { d3.end = true; continue; }
					calls1 = ivec4(calls0.w, calls1.xyz); calls0 = ivec4(current_instruction, calls0.xyz); // Already incremented, points to next
					stack_ptr++;
					current_instruction = branch_addr();
				}
				continue;
			case RSX_SCA_OPCODE_CLI:
				// Unknown
				continue;
			case RSX_SCA_OPCODE_RET:
				// Return
				if (dynamic_branch())
				{
					if (stack_ptr == 0) { d3.end = true; continue; } // The end of the program; the outputs are still to be written
					stack_ptr--; current_instruction = calls0.x; calls0 = ivec4(calls0.yzw, calls1.x); calls1 = ivec4(calls1.yzw, 0);
				}
				continue;
			case RSX_SCA_OPCODE_BRB:
				// Branch by boolean mask
				if (static_branch())
				{
					current_instruction = branch_addr();
				}
				continue;
			case RSX_SCA_OPCODE_CLB:
				// Call by boolean mask
				if (static_branch())
				{
					if (stack_ptr == MAX_STACK_DEPTH) { d3.end = true; continue; }
					calls1 = ivec4(calls0.w, calls1.xyz); calls0 = ivec4(current_instruction, calls0.xyz);
					stack_ptr++;
					current_instruction = branch_addr();
				}
				continue;
			//case RSX_SCA_OPCODE_PSH:
			//case RSX_SCA_OPCODE_POP:
			}

			write_sca(vec4(value));
		}
	}

#ifdef VULKAN
	// Inject FS custom payload
	write_fs_payload();
#endif

	// Unconditionally update COLOR0 and SPECULAR0
	write_output(1, 0);
	write_output(2, 1);

	// Conditionally update COLOR1 and SPECULAR1 depending on 2-sided mask
	if ((control & 1u) == 0u)
	{
		vo3 = vo1;
		vo4 = vo2;
	}
	else
	{
		// 2-sided lighting
		write_output(3, 2);
		write_output(4, 3);
	}

	if (!attribute_enabled(1 << 4))
	{
		vo5.x = 0;
	}

	if (attribute_enabled(1 << 5))
	{
		gl_PointSize = vo6.x;
	}
	else
	{
		gl_PointSize = point_size;
	}

	write_clip_distance(0, 6, is_user_clip_enabled(0), vo5.y * user_clip_factor(0));
	write_clip_distance(1, 7, is_user_clip_enabled(1), vo5.z * user_clip_factor(1));
	write_clip_distance(2, 8, is_user_clip_enabled(2), vo5.w * user_clip_factor(2));
	write_clip_distance(3, 9, is_user_clip_enabled(3), vo6.y * user_clip_factor(3));
	write_clip_distance(4, 10, is_user_clip_enabled(4), vo6.z * user_clip_factor(4));
	write_clip_distance(5, 11, is_user_clip_enabled(5), vo6.w * user_clip_factor(5));

	write_output(15, 12);
	write_output(6, 13);
	write_output(7, 14);
	write_output(8, 15);
	write_output(9, 16);
	write_output(10, 17);
	write_output(11, 18);
	write_output(12, 19);
	write_output(13, 20);
	write_output(14, 21);

	vec4 pos = vo0 * scale_offset_mat;

#ifdef Z_NEGATIVE_ONE_TO_ONE
	pos.z = (pos.z + pos.z) - pos.w;
#endif

#if defined(_EMULATE_ZCLIP_XFORM_STANDARD) || defined(_EMULATE_ZCLIP_XFORM_FALLBACK)
	// As the recompiler does: without it, everything drawn with a depth range other than 0 to 1 has the wrong depth
	pos = apply_zclip_xform(pos, z_near, z_far);
#endif

	gl_Position = pos;

	dest[0] = vo0;
	dest[1] = vo1;
	dest[2] = vo2;
	dest[3] = vo3;
	dest[4] = vo4;
	dest[5] = vo5;
	dest[6] = vo6;
	dest[7] = vo7;
	dest[8] = vo8;
	dest[9] = vo9;
	dest[10] = vo10;
	dest[11] = vo11;
	dest[12] = vo12;
	dest[13] = vo13;
	dest[14] = vo14;
	dest[15] = vo15;

	if ((control & 0x40000000u) != 0u)
	{
		// Test switch interp_why: a small triangle on the top row says what is wrong with this draw
		int why = 5;
		if (any(isnan(pos)) || any(isinf(pos))) why = 0;
		else if (dot(abs(_fetch_constant(0)) + abs(_fetch_constant(1)) + abs(_fetch_constant(2)) + abs(_fetch_constant(3)), vec4(1.)) == 0.) why = 1;
		else if (dot(abs(read_location(0).xyz), vec3(1.)) == 0.) why = 2;
		else if (dot(abs(vo0.xyz), vec3(1.)) == 0.) why = 3;
		else if (pos.w <= 0.) why = 4;

		const int corner = gl_VertexIndex % 3;
		gl_Position = vec4(-0.6 + 0.2 * float(why) + (corner == 1 ? 0.12 : 0.), -0.9 + (corner == 2 ? 0.2 : 0.), 0.5, 1.);
	}
}

)"