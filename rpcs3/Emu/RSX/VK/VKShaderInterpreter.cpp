#include "Utilities/File.h"
#include "stdafx.h"

#include "VKShaderInterpreter.h"
#include "VKVertexProgram.h"
#include "VKFragmentProgram.h"
#include "VKHelpers.h"
#include "VKRenderPass.h"

#include "Emu/RSX/Overlays/Shaders/shader_loading_dialog.h"
#include "Emu/RSX/Program/GLSLCommon.h"
#include "Emu/RSX/Program/ShaderInterpreter.h"
#include "Emu/RSX/rsx_methods.h"
#include "Emu/localized_string.h"
#include "Emu/RSX/Core/RSXContext.h"

#include <thread>
#include <unordered_set>
#include <deque>
#include <cstdio>
#include "Utilities/StrUtil.h"

#ifdef RPCS3_UWP
extern std::string g_uwp_rsx_flag_dir;
#endif

namespace vk
{
	using enum program_common::interpreter::compiler_option;
	using enum program_common::interpreter::cached_pipeline_flags;

#ifdef RPCS3_UWP
	// Registers of the two kinds of pixel stage. More of them end up in scratch memory, which reads back as zero on this driver.
	constexpr u32 uwp_small_full = 5, uwp_small_half = 10;
	constexpr u32 uwp_large_full = 6, uwp_large_half = 12;
#endif

	class async_pipe_compiler_context
	{
		vk::pipeline_props m_properties{};
		VkDevice m_device = VK_NULL_HANDLE;
		VkShaderModule m_vs = VK_NULL_HANDLE;
		VkShaderModule m_fs = VK_NULL_HANDLE;

		VkPipelineShaderStageCreateInfo m_shader_stages[2];
		VkPipelineDynamicStateCreateInfo m_dynamic_state_info{};
		VkPipelineVertexInputStateCreateInfo m_vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
		VkPipelineViewportStateCreateInfo m_vp{};
		VkPipelineMultisampleStateCreateInfo m_ms{};
		VkPipelineColorBlendStateCreateInfo m_cs{};
		VkPipelineTessellationStateCreateInfo m_ts{};

		std::vector<VkDynamicState> m_dynamic_state_descriptors
		{
			VK_DYNAMIC_STATE_VIEWPORT,
			VK_DYNAMIC_STATE_SCISSOR,
			VK_DYNAMIC_STATE_LINE_WIDTH,
			VK_DYNAMIC_STATE_BLEND_CONSTANTS,
			VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
			VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
			VK_DYNAMIC_STATE_STENCIL_REFERENCE,
			VK_DYNAMIC_STATE_DEPTH_BIAS
		};

	public:

		async_pipe_compiler_context(
			const vk::pipeline_props& props,
			VkDevice device,
			VkShaderModule vs,
			VkShaderModule fs)
			: m_properties(props)
			, m_device(device)
			, m_vs(vs)
			, m_fs(fs)
		{
#ifdef RPCS3_UWP
			if (g_uwp_static_pipeline_state)
			{
				// Stencil masks and depth bias are baked into the pipeline (VKPipelineCompiler.cpp)
				std::erase_if(m_dynamic_state_descriptors, [](VkDynamicState s)
				{
					return s == VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK || s == VK_DYNAMIC_STATE_STENCIL_WRITE_MASK || s == VK_DYNAMIC_STATE_DEPTH_BIAS;
				});
			}
#endif
		}

		VkGraphicsPipelineCreateInfo compile()
		{
			m_shader_stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
			m_shader_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
			m_shader_stages[0].module = m_vs;
			m_shader_stages[0].pName = "main";

			m_shader_stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO  };
			m_shader_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
			m_shader_stages[1].module = m_fs;
			m_shader_stages[1].pName = "main";

			if (vk::get_current_renderer()->get_depth_bounds_support())
			{
				m_dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_DEPTH_BOUNDS);
			}

			m_dynamic_state_info.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
			m_dynamic_state_info.pDynamicStates = m_dynamic_state_descriptors.data();
			m_dynamic_state_info.dynamicStateCount = ::size32(m_dynamic_state_descriptors);

			m_vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
			m_vp.viewportCount = 1;
			m_vp.scissorCount = 1;

			m_ms = m_properties.state.ms;
			ensure(m_ms.rasterizationSamples == VkSampleCountFlagBits((m_properties.renderpass_key >> 16) & 0xF)); // "Multisample state mismatch!"
			if (m_ms.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT)
			{
				// Update the sample mask pointer
				m_ms.pSampleMask = &m_properties.state.temp_storage.msaa_sample_mask;
			}

			// Rebase pointers from pipeline structure in case it is moved/copied
			m_cs = m_properties.state.cs;
			m_cs.pAttachments = m_properties.state.att_state;

			m_ts = {};
			m_ts.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;

			VkGraphicsPipelineCreateInfo info = {};
			info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
			info.pVertexInputState = &m_vi;
			info.pInputAssemblyState = &m_properties.state.ia;
			info.pRasterizationState = &m_properties.state.rs;
			info.pColorBlendState = &m_cs;
			info.pMultisampleState = &m_ms;
			info.pViewportState = &m_vp;
			info.pDepthStencilState = &m_properties.state.ds;
			info.pTessellationState = &m_ts;
			info.stageCount = 2;
			info.pStages = m_shader_stages;
			info.pDynamicState = &m_dynamic_state_info;
			info.layout = VK_NULL_HANDLE;
			info.basePipelineIndex = -1;
			info.basePipelineHandle = VK_NULL_HANDLE;
			info.renderPass = vk::get_renderpass(m_device, m_properties.renderpass_key);
			return info;
		}
	};

	u32 shader_interpreter::init(std::shared_ptr<VKVertexProgram>& vk_prog, u64 compiler_options) const
	{
		std::memset(&vk_prog->binding_table, 0xff, sizeof(vk_prog->binding_table));

		u32 location = 0;
		vk_prog->binding_table.vertex_buffers_location = location;
		location += 3;

		vk_prog->binding_table.context_buffer_location = location++;

		if (vk::emulate_conditional_rendering())
		{
			vk_prog->binding_table.cr_pred_buffer_location = location++;
		}

		if (compiler_options & COMPILER_OPT_ENABLE_INSTANCING)
		{
			vk_prog->binding_table.instanced_lut_buffer_location = location++;
			vk_prog->binding_table.instanced_cbuf_location = location++;
		}
		else
		{
			vk_prog->binding_table.cbuf_location = location++;
		}

		// Return next index
		return location;
	}

	u32 shader_interpreter::init(std::shared_ptr<VKFragmentProgram>& vk_prog, u64 /*compiler_opt*/) const
	{
		std::memset(&vk_prog->binding_table, 0xff, sizeof(vk_prog->binding_table));

		vk_prog->binding_table.context_buffer_location = 0;
		vk_prog->binding_table.tex_param_location = 1;
		vk_prog->binding_table.polygon_stipple_params_location = 2;

		// Return next index
		return 3;
	}

#ifdef RPCS3_UWP
	// Anything a stand-in shader cannot keep in the GPU's own registers is lost on Xbox (spilled values read back as
	// zero), so its register file is made as small as the programs need.
	static u32 uwp_interp_size(const char* name, u32 def)
	{
		if (const fs::file f{g_uwp_rsx_flag_dir + name}; f && !g_uwp_rsx_flag_dir.empty())
		{
			return std::clamp<u32>(std::atoi(f.to_string().c_str()), 1, 48);
		}

		return def;
	}

	static void uwp_replace_block(std::string& src, const std::string& name, const std::string& text)
	{
		const usz begin = src.find("//" + name + "_BEGIN");
		const usz end = src.find("//" + name + "_END");
		ensure(begin != umax && end != umax);
		src.replace(begin, end - begin, text);
	}

	static std::string uwp_reg_tree(u32 count, const std::function<std::string(u32)>& op)
	{
		std::string out = "	switch (index >> 2u)\n	{\n";
		for (u32 g = 0; g < count; g += 4)
		{
			fmt::append(out, "	case %uu: switch (index & 3u) { ", g / 4);
			for (u32 k = g; k < std::min(count, g + 4); k++) fmt::append(out, "case %uu: %s; break; ", k - g, op(k));
			out += "} break;\n";
		}
		return out + "	}\n";
	}

	static std::string uwp_reg_list(const char* name, u32 count, const char* sep)
	{
		std::string out;
		for (u32 i = 0; i < count; i++) fmt::append(out, "%s%s%u", i ? sep : "", name, i);
		return out;
	}

	static void uwp_size_fragment_registers(std::string& src, u32 full, u32 half)
	{
		const auto get = [&](u32 i) { return i < full ? fmt::format("result = rf%u", i) : fmt::format("result = load_half(rh%u)", i - full); };
		const auto set = [&](u32 i) { return i < full ? fmt::format("rf%u = value", i) : fmt::format("rh%u = store_half(value)", i - full); };

		uwp_replace_block(src, "REGS", fmt::format("#define FULL_REGS %uu\n#define HALF_REGS %uu\nvec4 %s;\nuvec2 %s;\n"
			"#define load_half(r) vec4(unpackHalf2x16(r.x), unpackHalf2x16(r.y))\n"
			"#define store_half(v) uvec2(packHalf2x16(v.xy), packHalf2x16(v.zw))\n\n"
			"vec4 get_reg(const in uint index)\n{\n	vec4 result = vec4(0.);\n%s	return result;\n}\n\n"
			"void set_reg(const in uint index, const in vec4 value)\n{\n%s}\n",
			full, half, uwp_reg_list("rf", full, ", "), uwp_reg_list("rh", half, ", "), uwp_reg_tree(full + half, get), uwp_reg_tree(full + half, set)));

		uwp_replace_block(src, "REGS_INIT", fmt::format("	%s = vr_zero;\n	%s = uvec2(0u);\n", uwp_reg_list("rf", full, " = "), uwp_reg_list("rh", half, " = ")));

		// CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS
		const u32 half_out[] = { 0, 4, 6, 8 }, full_out[] = { 0, 2, 3, 4 };
		std::string out = "	if ((shader_control & 0x40u) != 0u)\n	{\n";
		for (u32 i = 0; i < 4; i++) out += full_out[i] < full ? fmt::format("		ocol%u = rf%u;\n", i, full_out[i]) : fmt::format("		ocol%u = vr_zero;\n", i);
		out += "	}\n	else\n	{\n";
		for (u32 i = 0; i < 4; i++) out += half_out[i] < half ? fmt::format("		ocol%u = load_half(rh%u);\n", i, half_out[i]) : fmt::format("		ocol%u = vr_zero;\n", i);
		uwp_replace_block(src, "REGS_OUT", out + "	}\n");
	}

	static void uwp_size_vertex_temps(std::string& src, u32 count)
	{
		uwp_replace_block(src, "TEMPS", "vec4 " + uwp_reg_list("tr", count, ", ") + ";\n");
		uwp_replace_block(src, "TEMPS_INIT", "	" + uwp_reg_list("tr", count, " = ") + " = vec4(0.);\n");
		uwp_replace_block(src, "TEMPS_ACCESS", fmt::format("vec4 get_temp(const in uint index)\n{\n	vec4 result = vec4(0.);\n%s	return result;\n}\n\n"
			"void set_temp(const in uint index, const in vec4 value)\n{\n%s}\n",
			uwp_reg_tree(count, [](u32 i) { return fmt::format("result = tr%u", i); }), uwp_reg_tree(count, [](u32 i) { return fmt::format("tr%u = value", i); })));
	}
#endif

	std::shared_ptr<VKVertexProgram> shader_interpreter::build_vs(u64 compiler_options)
	{
		compiler_options &= COMPILER_OPT_ALL_VS_MASK;
		{
			reader_lock lock(m_vs_shader_cache_lock);
			if (auto found = m_vs_shader_cache.find(compiler_options);
				found != m_vs_shader_cache.end())
			{
				return found->second;
			}
		}

		::glsl::shader_properties properties{};
		properties.domain = ::glsl::program_domain::glsl_vertex_program;
		properties.require_lit_emulation = true;
		properties.require_clip_plane_functions = true;
		properties.emulate_zclip_transform = true;
		properties.emulate_depth_clip_only = vk::get_current_renderer()->get_shader_types_support().allow_float64;
#ifdef RPCS3_UWP
		properties.emulate_depth_clip_only = false; // the same as VKVertexProgram.cpp: both must give the same depth
#endif

		RSXVertexProgram null_prog;
		std::string shader_str;
		ParamArray arr;

		// Initialize binding layout
		auto vk_prog = std::make_shared<VKVertexProgram>();
		const u32 vertex_instruction_start = init(vk_prog, compiler_options);

		null_prog.ctrl = (compiler_options & COMPILER_OPT_ENABLE_INSTANCING)
			? RSX_SHADER_CONTROL_INSTANCED_CONSTANTS
			: 0;
		VKVertexDecompilerThread comp(null_prog, shader_str, arr, *vk_prog);

		// Initialize compiler properties
		comp.properties.has_indexed_constants = true;

		ParamType uniforms = { PF_PARAM_UNIFORM, "vec4" };
		uniforms.items.emplace_back("vc[468]", -1);

		std::stringstream builder;
		comp.insertHeader(builder);
		comp.insertConstants(builder, { uniforms });
		comp.insertInputs(builder, {});

		// Outputs
		builder << "layout(location=16) out flat uvec4 draw_params_payload;\n\n";

		builder <<
		"#define xform_constants_offset get_draw_params().xform_constants_offset\n"
		"#define scale_offset_mat get_vertex_context().scale_offset_mat\n"
		"#define transform_branch_bits get_vertex_context().transform_branch_bits\n"
		"#define point_size get_vertex_context().point_size\n"
		"#define z_near get_vertex_context().z_near\n"
		"#define z_far get_vertex_context().z_far\n\n";

		// Insert vp stream input
		builder << "\n"
		"layout(std140, set=0, binding=" << vertex_instruction_start << ") readonly restrict buffer VertexInstructionBlock\n"
		"{\n"
		"	uint base_address;\n"
		"	uint entry;\n"
		"	uint output_mask;\n"
		"	uint control;\n"
		"	uvec4 vp_instructions[];\n"
		"};\n\n";

		if (compiler_options & COMPILER_OPT_ENABLE_VTX_TEXTURES)
		{
			// FIXME: Unimplemented
			rsx_log.todo("Vertex textures are currently not implemented for the shader interpreter.");
		}

		if (compiler_options & COMPILER_OPT_ENABLE_INSTANCING)
		{
			builder << "#define _ENABLE_INSTANCED_CONSTANTS\n";
		}

		if (compiler_options)
		{
			builder << "\n";
		}

		::glsl::insert_glsl_legacy_function(builder, properties);
		::glsl::insert_vertex_input_fetch(builder, ::glsl::glsl_rules::glsl_rules_vulkan);
		comp.insertFSExport(builder);

		builder << program_common::interpreter::get_vertex_interpreter();
		std::string s = builder.str();
#ifdef RPCS3_UWP
		const u32 temps = uwp_interp_size("interp_vt", 12);
		rsx_log.success("UWP: stand-in vertex temps %u", temps);
		uwp_size_vertex_temps(s, temps);
#endif

		auto vs = &vk_prog->shader;
		vs->create(::glsl::program_domain::glsl_vertex_program, s);
		vs->compile();

		// Declare local inputs
		auto vs_inputs = comp.get_inputs();

		vs_inputs.push_back(vk::glsl::program_input::make
		(
			::glsl::glsl_vertex_program,
			"VertexInstructionBlock",
			glsl::input_type_storage_buffer,
			0,
			vertex_instruction_start
		));

		vk_prog->SetInputs(vs_inputs);

		std::lock_guard lock(m_vs_shader_cache_lock);
		m_vs_shader_cache[compiler_options] = vk_prog;
		return vk_prog;
	}

	std::shared_ptr<VKFragmentProgram> shader_interpreter::build_fs(u64 compiler_options)
	{
		compiler_options &= COMPILER_OPT_ALL_FS_MASK;
		{
			reader_lock lock(m_fs_shader_cache_lock);
			if (auto found = m_fs_shader_cache.find(compiler_options);
				found != m_fs_shader_cache.end())
			{
				return found->second;
			}
		}

		::glsl::shader_properties properties
		{
			.domain = ::glsl::program_domain::glsl_fragment_program,
			.require_lit_emulation = true,
			.ROP_channel_remap = !!(compiler_options & COMPILER_OPT_ENABLE_ROP_REMAP),
		};

		u32 len;
		ParamArray arr;
		std::string shader_str;
		RSXFragmentProgram frag;

		frag.ctrl |= RSX_SHADER_CONTROL_INTERPRETER_MODEL;

		auto vk_prog = std::make_shared<VKFragmentProgram>();
		const u32 fragment_instruction_start = init(vk_prog, compiler_options);
		const u32 fragment_textures_start = fragment_instruction_start + 1;

		VKFragmentDecompilerThread comp(shader_str, arr, frag, len, *vk_prog);

		std::stringstream builder;
		builder <<
		"#version 450\n"
		"#extension GL_EXT_scalar_block_layout : require\n"
		"#extension GL_EXT_uniform_buffer_unsized_array : require\n"
		"#extension GL_ARB_separate_shader_objects : enable\n\n";

		::glsl::insert_subheader_block(builder);
		comp.insertConstants(builder);

		builder << "layout(location=16) in flat uvec4 draw_params_payload;\n\n";

		builder <<
		"#define fog_param0 fs_contexts[_fs_context_offset].fog_param0\n"
		"#define fog_param1 fs_contexts[_fs_context_offset].fog_param1\n"
		"#define fog_mode fs_contexts[_fs_context_offset].fog_mode\n"
		"#define wpos_scale fs_contexts[_fs_context_offset].wpos_scale\n"
		"#define wpos_bias fs_contexts[_fs_context_offset].wpos_bias\n\n";

#ifdef RPCS3_UWP
		builder << "#define WITH_ALPHA_TEST_AT_RUN_TIME\n";
#endif

		if (compiler_options & COMPILER_OPT_ENABLE_ALPHA_TEST_GE)
		{
			builder << "#define ALPHA_TEST_GEQUAL\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_ALPHA_TEST_G)
		{
			builder << "#define ALPHA_TEST_GREATER\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_ALPHA_TEST_LE)
		{
			builder << "#define ALPHA_TEST_LEQUAL\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_ALPHA_TEST_L)
		{
			builder << "#define ALPHA_TEST_LESS\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_ALPHA_TEST_EQ)
		{
			builder << "#define ALPHA_TEST_EQUAL\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_ALPHA_TEST_NE)
		{
			builder << "#define ALPHA_TEST_NEQUAL\n";
		}

		if (!(compiler_options & COMPILER_OPT_ENABLE_F32_EXPORT))
		{
			builder << "#define WITH_HALF_OUTPUT_REGISTER\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_DEPTH_EXPORT)
		{
			builder << "#define WITH_DEPTH_EXPORT\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_FLOW_CTRL)
		{
			builder << "#define WITH_FLOW_CTRL\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_PACKING)
		{
			builder << "#define WITH_PACKING\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_KIL)
		{
			builder << "#define WITH_KIL\n";
		}

		if (compiler_options & COMPILER_OPT_ENABLE_STIPPLING)
		{
			builder << "#define WITH_STIPPLING\n";
		}

		const char* type_names[] = { "sampler1D", "sampler2D", "sampler3D", "samplerCube" };
		if (compiler_options & COMPILER_OPT_ENABLE_TEXTURES)
		{
			builder << "#define WITH_TEXTURES\n\n";

			for (int i = 0, bind_location = fragment_textures_start; i < 4; ++i)
			{
				builder << "layout(set=1, binding=" << bind_location++ << ") " << "uniform " << type_names[i] << " " << type_names[i] << "_array[16];\n";
			}

			builder << "\n"
				"#undef  TEX_PARAM\n"
				"#define TEX_PARAM(index) texture_parameters[index + texture_base_index]\n"
				"#define IS_TEXTURE_RESIDENT(index) true\n"
				"#define SAMPLER1D(index) sampler1D_array[index]\n"
				"#define SAMPLER2D(index) sampler2D_array[index]\n"
				"#define SAMPLER3D(index) sampler3D_array[index]\n"
				"#define SAMPLERCUBE(index) samplerCube_array[index]\n"
				"#define texture_base_index _fs_texture_base_index\n\n";

			using bits = rsx::texture_control_bits;
			builder << "#define WITH_TEXEL_CONVERSION\n"
				"#define CLAMP_COORDS_BIT " << static_cast<u32>(bits::CLAMP_TEXCOORDS_BIT) << "\n"
				"#define TEXEL_GAMMA_BIT " << static_cast<u32>(bits::GAMMA_A) << "\n"
				"#define TEXEL_EXPAND_BIT " << static_cast<u32>(bits::EXPAND_A) << "\n"
				"#define TEXEL_SEXT_BIT " << static_cast<u32>(bits::SEXT_A) << "\n"
				"#define TEXEL_ALPHAKILL_BIT " << static_cast<u32>(bits::ALPHAKILL) << "\n"
				"#define TEXEL_RENORMALIZE_BIT " << static_cast<u32>(bits::RENORMALIZE) << "\n"
				"#define TEXEL_BIASED_RENORM_BIT " << static_cast<u32>(bits::FF_BIASED_RENORM_BIT) << "\n"
				"#define TEXEL_16BIT_BIT " << static_cast<u32>(bits::FF_16BIT_CHANNELS_BIT) << "\n\n";
		}

		builder <<
			"layout(std430, set=1, binding=" << fragment_instruction_start << ") readonly restrict buffer FragmentInstructionBlock\n"
			"{\n"
			"	uint shader_control;\n"
			"	uint texture_control;\n"
			"	uint debug_show;\n" // the textures in use, top bit = test switch interp_show
			"	uint program_info;\n" // length, full and half registers in use (fragment_program_info)
			"	uvec4 fp_instructions[];\n"
			"};\n\n";

		builder <<
			"	uint rop_control = fs_contexts[_fs_context_offset].rop_control;\n"
			"	float alpha_ref = fs_contexts[_fs_context_offset].alpha_ref;\n\n";

		::glsl::insert_glsl_legacy_function(builder, properties);
		builder << program_common::interpreter::get_fragment_interpreter();
		std::string s = builder.str();
#ifdef RPCS3_UWP
		const bool large = !!(compiler_options & COMPILER_OPT_ENABLE_LARGE_FS);
		const u32 full = large ? uwp_large_full : uwp_interp_size("interp_fr", uwp_small_full);
		const u32 half = large ? uwp_large_half : uwp_interp_size("interp_hr", uwp_small_half);
		rsx_log.success("UWP: stand-in pixel registers %u full, %u half", full, half);
		uwp_size_fragment_registers(s, full, half);
#endif

		auto fs = &vk_prog->shader;
		fs->create(::glsl::program_domain::glsl_fragment_program, s);
		fs->compile();

		// Declare local inputs
		auto inputs = comp.get_inputs();

		vk::glsl::program_input in = vk::glsl::program_input::make
		(
			::glsl::glsl_fragment_program,
			"FragmentInstructionBlock",
			glsl::input_type_storage_buffer,
			1,
			fragment_instruction_start
		);
		inputs.push_back(in);

		if (compiler_options & COMPILER_OPT_ENABLE_TEXTURES)
		{
			for (int i = 0, location = fragment_textures_start; i < 4; ++i, ++location)
			{
				in.location = location;
				in.name = std::string(type_names[i]) + "_array[16]";
				in.type = glsl::input_type_texture;
				inputs.push_back(in);
			}
		}

		vk_prog->SetInputs(inputs);

		std::lock_guard lock(m_fs_shader_cache_lock);
		m_fs_shader_cache[compiler_options] = vk_prog;
		return vk_prog;
	}

	void shader_interpreter::init(rsx::context* ctx, const vk::render_device& dev)
	{
		m_ctx = ctx;
		m_device = dev;
	}

	void shader_interpreter::destroy()
	{
#ifdef RPCS3_UWP
		uwp_stop_worker();
#endif
		m_current_interpreter.reset();
		m_program_cache.clear();
		m_vs_shader_cache.clear();
		m_fs_shader_cache.clear();
	}

	std::shared_ptr<glsl::program> shader_interpreter::link(const vk::pipeline_props& properties, u64 compiler_opt, bool async, async_build_fn_callback async_callback)
	{
		auto vs = build_vs(compiler_opt);
		auto fs = build_fs(compiler_opt);

		async_pipe_compiler_context context{ properties, m_device, vs->shader.get_handle(), fs->shader.get_handle() };
		auto create_graphics_info_fn = [=]() mutable
		{
			return context.compile();
		};

		auto callback_fn = [=, this](std::unique_ptr<glsl::program>& prog)
		{
			if (!async)
			{
				return;
			}

			pipeline_key key{};
			key.compiler_opt = compiler_opt;
			key.properties = properties;

			std::shared_ptr<glsl::program> result = std::move(prog);
			std::lock_guard lock(this->m_program_cache_lock);

			pipeline_cache_entry_t cached_program
			{
				.flags = 0,
				.program = result
			};
			this->m_program_cache[key] = cached_program;

			if (async_callback)
			{
				async_callback(result);
			}
		};

		vk::pipe_compiler::op_flags flags = vk::pipe_compiler::SEPARATE_SHADER_OBJECTS;
		flags |= (async ? vk::pipe_compiler::COMPILE_DEFERRED : vk::pipe_compiler::COMPILE_INLINE);

		auto compiler = vk::get_pipe_compiler();
		auto program = compiler->compile(
			create_graphics_info_fn,
			flags,
			callback_fn,
			vs->uniforms,
			fs->uniforms);

		return program;
	}

	void shader_interpreter::update_fragment_textures(const std::array<VkDescriptorImageInfoEx, 68>& sampled_images)
	{
		// FIXME: Cannot use m_fragment_textures.start now since each interpreter has its own binding layout
		auto [set, binding] = m_current_interpreter->get_uniform_location(::glsl::glsl_fragment_program, glsl::input_type_texture, "sampler1D_array[16]");
		if (binding == umax)
		{
			return;
		}

		const VkDescriptorImageInfoEx* texture_ptr = sampled_images.data();
		for (u32 i = 0; i < 4; ++i, ++binding, texture_ptr += 16)
		{
			m_current_interpreter->bind_uniform_array({ texture_ptr, 16 }, set, binding);
		}
	}

	glsl::program* shader_interpreter::get(
		const vk::pipeline_props& properties,
		const program_hash_util::fragment_program_utils::fragment_program_metadata& fp_metadata,
		const program_hash_util::vertex_program_utils::vertex_program_metadata& vp_metadata,
		u32 vp_ctrl,
		u32 fp_ctrl)
	{
		pipeline_key key;
		key.compiler_opt = 0;
		key.properties = properties;

		if (fp_ctrl & RSX_SHADER_CONTROL_ALPHA_TEST) [[unlikely]]
		{
			switch (m_ctx->draw_state.fragment_env.alpha_func)
			{
			case rsx::comparison_function::always:
				break;
			case rsx::comparison_function::never:
				return nullptr;
			case rsx::comparison_function::greater_or_equal:
				key.compiler_opt |= COMPILER_OPT_ENABLE_ALPHA_TEST_GE;
				break;
			case rsx::comparison_function::greater:
				key.compiler_opt |= COMPILER_OPT_ENABLE_ALPHA_TEST_G;
				break;
			case rsx::comparison_function::less_or_equal:
				key.compiler_opt |= COMPILER_OPT_ENABLE_ALPHA_TEST_LE;
				break;
			case rsx::comparison_function::less:
				key.compiler_opt |= COMPILER_OPT_ENABLE_ALPHA_TEST_L;
				break;
			case rsx::comparison_function::equal:
				key.compiler_opt |= COMPILER_OPT_ENABLE_ALPHA_TEST_EQ;
				break;
			case rsx::comparison_function::not_equal:
				key.compiler_opt |= COMPILER_OPT_ENABLE_ALPHA_TEST_NE;
				break;
			}
		}

		if (fp_ctrl & CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT) key.compiler_opt |= COMPILER_OPT_ENABLE_DEPTH_EXPORT;
		if (fp_ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS) key.compiler_opt |= COMPILER_OPT_ENABLE_F32_EXPORT;
		if (fp_ctrl & RSX_SHADER_CONTROL_USES_KIL) key.compiler_opt |= COMPILER_OPT_ENABLE_KIL;
		if (fp_ctrl & RSX_SHADER_CONTROL_ROP_OUTPUT_REMAP) key.compiler_opt |= COMPILER_OPT_ENABLE_ROP_REMAP;
		if (fp_metadata.referenced_textures_mask) key.compiler_opt |= COMPILER_OPT_ENABLE_TEXTURES;
		if (fp_metadata.has_branch_instructions) key.compiler_opt |= COMPILER_OPT_ENABLE_FLOW_CTRL;
		if (fp_metadata.has_pack_instructions) key.compiler_opt |= COMPILER_OPT_ENABLE_PACKING;
		if (fp_ctrl & RSX_SHADER_CONTROL_POLYGON_STIPPLE) key.compiler_opt |= COMPILER_OPT_ENABLE_STIPPLING;
		if (vp_ctrl & RSX_SHADER_CONTROL_INSTANCED_CONSTANTS) key.compiler_opt |= COMPILER_OPT_ENABLE_INSTANCING;
		if (vp_metadata.referenced_textures_mask) key.compiler_opt |= COMPILER_OPT_ENABLE_VTX_TEXTURES;

		if (m_current_key == key) [[likely]]
		{
			return m_current_interpreter.get();
		}
		else
		{
			m_current_pipeline_info_ex = *get_pipeline_info_ex(key.compiler_opt);
			m_current_key = key;
		}

		{
			reader_lock lock(m_program_cache_lock);

			auto found = m_program_cache.find(key);
			if (found != m_program_cache.end()) [[likely]]
			{
				m_current_interpreter = found->second.program;

				if ((found->second.flags & (CACHED_PIPE_UNOPTIMIZED | CACHED_PIPE_RECOMPILING)) == CACHED_PIPE_UNOPTIMIZED)
				{
					found->second.flags |= CACHED_PIPE_RECOMPILING;
					link(properties, key.compiler_opt, true, {});
				}

				return m_current_interpreter.get();
			}
		}

		const auto start = std::chrono::steady_clock::now();

		m_current_interpreter = link(properties, key.compiler_opt);

		const auto end = std::chrono::steady_clock::now();

		auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);
		if (duration > std::chrono::milliseconds(1000))
		{
			rsx_log.error("Cache miss");
		}

		pipeline_cache_entry_t cache_entry
		{
			.flags = 0,
			.program = m_current_interpreter
		};

		std::lock_guard lock(m_program_cache_lock);
		m_program_cache[key] = cache_entry;
		return m_current_interpreter.get();
	}

#ifdef RPCS3_UWP
	bool g_uwp_interp_bench = false; // test switch interp_bench: time each kind of interpreter pipeline once

	void shader_interpreter::uwp_bench()
	{
		const auto pdev = vk::get_current_renderer();
		const auto depth_format = pdev->get_formats_support().d24_unorm_s8 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;

		vk::pipeline_props base{};
		base.state.set_attachment_count(1);
		base.state.enable_cull_face(VK_CULL_MODE_BACK_BIT);
		base.state.set_primitive_type(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
		base.state.set_color_mask(0, true, true, true, true);
		base.state.enable_depth_clamp(true);
		base.state.enable_depth_test(VK_COMPARE_OP_LESS);
		base.state.set_depth_mask(true);
		base.renderpass_key = vk::get_renderpass_key(VK_FORMAT_B8G8R8A8_UNORM, depth_format);

		// The driver forgets a shader with its last pipeline
		std::vector<std::unique_ptr<glsl::program>> keep;

		const auto run = [&](const char* name, u64 opt, const vk::pipeline_props& props)
		{
			if (thread_ctrl::state() == thread_state::aborting)
				return;

			auto vs = build_vs(opt);
			auto fs = build_fs(opt);
			const u64 t = get_system_time();
			auto program = vk::get_pipe_compiler()->compile(props, vs->shader.get_handle(), fs->shader.get_handle(),
				vk::pipe_compiler::COMPILE_INLINE | vk::pipe_compiler::SEPARATE_SHADER_OBJECTS, {}, vs->uniforms, fs->uniforms);
			rsx_log.success("UWP interpreter bench: %s, options 0x%x: %.0f ms%s", name, opt, (get_system_time() - t) / 1000., program ? "" : " FAILED");
			keep.push_back(std::move(program));
		};

		const u64 tex = COMPILER_OPT_ENABLE_TEXTURES, pack = COMPILER_OPT_ENABLE_PACKING, kil = COMPILER_OPT_ENABLE_KIL, flow = COMPILER_OPT_ENABLE_FLOW_CTRL, rop = COMPILER_OPT_ENABLE_ROP_REMAP;
		const u64 all = tex | pack | kil | flow | rop;

		// Each first shader, smallest first
		run("first", 0, base);
		run("first", tex, base);
		run("first", tex | kil, base);
		run("first", tex | rop, base);
		run("first", tex | pack, base);
		run("first", tex | flow, base);
		run("first", all, base);
		run("again", all, base);

		// Each other state with the same shaders
		auto p = base;
		p.state.set_primitive_type(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP); run("strip", all, p);
		p = base; p.state.set_primitive_type(VK_PRIMITIVE_TOPOLOGY_LINE_LIST); run("lines", all, p);
		p = base; p.state.set_primitive_type(VK_PRIMITIVE_TOPOLOGY_POINT_LIST); run("points", all, p);
		p = base; p.state.enable_cull_face(VK_CULL_MODE_FRONT_BIT); run("other cull", all, p);
		p = base; p.state.enable_depth_test(VK_COMPARE_OP_LESS_OR_EQUAL); run("depth less equal", all, p);
		p = base; p.state.enable_depth_test(VK_COMPARE_OP_EQUAL); run("depth equal", all, p);
		p = base; p.state.set_depth_mask(false); run("no depth write", all, p);
		p = base; p.state.set_color_mask(0, true, true, true, false); run("mask without alpha", all, p);
		p = base; p.state.set_color_mask(0, false, false, false, false); run("mask nothing", all, p);
		p = base; p.state.enable_depth_bias(true); run("depth bias", all, p);
		p = base; p.state.enable_blend(0, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD); run("blend alpha", all, p);
		p.state.enable_blend(0, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD); run("blend add", all, p);
		p = base; p.renderpass_key = vk::get_renderpass_key(VK_FORMAT_R8G8B8A8_UNORM, depth_format); run("rgba8", all, p);
		p = base; p.renderpass_key = vk::get_renderpass_key(VK_FORMAT_R16G16B16A16_SFLOAT, depth_format); run("rgba16f", all, p);
		p = base; p.renderpass_key = vk::get_renderpass_key(VK_FORMAT_R32_SFLOAT, depth_format); run("r32f", all, p);
		p = base; p.renderpass_key = vk::get_renderpass_key(VK_FORMAT_R32G32B32A32_SFLOAT, depth_format); run("rgba32f", all, p);
		p = base; p.renderpass_key = vk::get_renderpass_key(VK_FORMAT_B8G8R8A8_UNORM); p.state.ds.depthTestEnable = VK_FALSE; p.state.set_depth_mask(false); run("no depth buffer", all, p);
		p = base; p.renderpass_key = vk::get_renderpass_key(VK_FORMAT_B8G8R8A8_UNORM, depth_format, 2); p.state.set_attachment_count(2); p.state.set_color_mask(1, true, true, true, true); run("2 targets", all, p);
		p = base; p.renderpass_key = vk::get_renderpass_key(VK_FORMAT_B8G8R8A8_UNORM, depth_format, 4); p.state.set_attachment_count(4); for (int i = 1; i < 4; i++) p.state.set_color_mask(i, true, true, true, true); run("4 targets", all, p);

		// The same changes with a small shader
		p = base; p.renderpass_key = vk::get_renderpass_key(VK_FORMAT_R16G16B16A16_SFLOAT, depth_format); run("rgba16f", tex, p);
		p = base; p.state.set_primitive_type(VK_PRIMITIVE_TOPOLOGY_LINE_LIST); run("lines", tex, p);
		rsx_log.success("UWP interpreter bench: done");
	}

	void shader_interpreter::uwp_stop_worker()
	{
		for (auto& worker : m_uwp_workers)
		{
			if (worker) *worker = thread_state::aborting;
		}
		for (auto& worker : m_uwp_workers)
		{
			worker.reset();
		}
		m_uwp_jobs.pop_all();
		m_uwp_waiting.clear();
		m_uwp_kinds.clear();
		m_uwp_building.clear();
		m_uwp_needed.clear();
		m_uwp_needed_changed = false;
		m_uwp_made = 0;
		m_uwp_asked.clear();
	}

	// What decides if the driver has to compile shader code for a pipeline
	u64 shader_interpreter::uwp_kind(const pipeline_key& key)
	{
		u64 result = key.compiler_opt ^ rpcs3::hash64(key.properties.renderpass_key, key.properties.state.cs.attachmentCount);

		for (u32 i = 0; i < key.properties.state.cs.attachmentCount; i++)
		{
			auto att = key.properties.state.att_state[i];
			att.colorWriteMask = 0;

			if (!att.blendEnable)
			{
				att = {};
			}

			result = rpcs3::hash64(result, rpcs3::hash_struct(att));
		}

		return result;
	}

	std::vector<shader_interpreter::uwp_job> shader_interpreter::uwp_common_pipelines() const
	{
		const auto pdev = vk::get_current_renderer();
		const auto depth_format = pdev->get_formats_support().d24_unorm_s8 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
		const u64 options = COMPILER_OPT_ENABLE_TEXTURES | COMPILER_OPT_ENABLE_KIL | COMPILER_OPT_ENABLE_ROP_REMAP | COMPILER_OPT_ENABLE_FLOW_CTRL | COMPILER_OPT_ENABLE_PACKING;

		pipeline_key base{};
		base.compiler_opt = options;
		base.properties.state.set_attachment_count(1);
		base.properties.state.enable_cull_face(VK_CULL_MODE_BACK_BIT);
		base.properties.state.set_primitive_type(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
		base.properties.state.set_color_mask(0, true, true, true, true);
		base.properties.state.enable_depth_clamp(true);
		base.properties.state.enable_depth_test(VK_COMPARE_OP_LESS_OR_EQUAL);
		base.properties.state.set_depth_mask(true);

		const u64 pass = vk::get_renderpass_key(VK_FORMAT_B8G8R8A8_UNORM, depth_format);
		base.properties.renderpass_key = vk::get_renderpass_format_key(pass);

		std::vector<uwp_job> result;
		const auto add = [&](const pipeline_key& key, u64 renderpass_key)
		{
			result.push_back(uwp_job{ key, renderpass_key, get_system_time(), !result.empty() });
		};
		const auto blend = [](pipeline_key& key, VkBlendFactor src, VkBlendFactor dst)
		{
			key.properties.state.enable_blend(0, src, src, dst, dst, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD);
		};

		// What the games looked at so far needed most, those of several games first. Depth, culling and topology do not matter here (uwp_kind).
		const auto no_depth = [](pipeline_key& key)
		{
			key.properties.state.ds.depthTestEnable = VK_FALSE;
			key.properties.state.ds.depthWriteEnable = VK_FALSE;
		};
		const auto with_pass = [&](pipeline_key key, u64 renderpass_key)
		{
			key.properties.renderpass_key = vk::get_renderpass_format_key(renderpass_key);
			add(key, renderpass_key);
		};

		add(base, pass);

		auto alpha = base;
		blend(alpha, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
		add(alpha, pass);

		// Full screen passes
		auto flat = base;
		no_depth(flat);
		with_pass(flat, vk::get_renderpass_key(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_UNDEFINED));

		// Shadow maps and depth passes
		auto depth_only = base;
		depth_only.properties.state.set_attachment_count(0);
		with_pass(depth_only, vk::get_renderpass_key(VK_FORMAT_UNDEFINED, depth_format));
		with_pass(depth_only, vk::get_renderpass_key(VK_FORMAT_UNDEFINED, VK_FORMAT_D16_UNORM));

		auto key = base;
		blend(key, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE);
		add(key, pass);

		key = base;
		blend(key, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
		add(key, pass);

		key = alpha;
		no_depth(key);
		with_pass(key, vk::get_renderpass_key(VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_UNDEFINED));

		key = base;
		blend(key, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE);
		add(key, pass);

		// Games with 2x anti-aliasing
		const u64 pass_2x = vk::get_renderpass_key(VK_FORMAT_B8G8R8A8_UNORM, depth_format, 1, 2);
		for (pipeline_key key_2x : { base, alpha })
		{
			key_2x.properties.state.set_multisample_state(2, 0xffff, true, false, false);
			key_2x.properties.state.set_multisample_shading_rate(1.f);
			with_pass(key_2x, pass_2x);
		}

		// HDR targets
		with_pass(base, vk::get_renderpass_key(VK_FORMAT_R16G16B16A16_SFLOAT, depth_format));
		with_pass(flat, vk::get_renderpass_key(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED));

		return result;
	}

	std::string shader_interpreter::uwp_kinds_path()
	{
		const std::string& cache = g_uwp_pipeline_cache_path;
		return cache.empty() ? std::string() : cache.substr(0, cache.find_last_of('/') + 1) + "interpreter_kinds.bin";
	}

	namespace
	{
		struct uwp_kinds_header
		{
			u32 magic = 0x4b495647; // GVIK
			u32 version = 2; // 2: one kind for every alpha test and output register
			u32 entry_size = 0;
			u32 count = 0;
			u64 hash = 0;
		};

		struct uwp_kinds_entry
		{
			u64 compiler_opt;
			u64 renderpass_key;
			vk::pipeline_props properties;
		};

		constexpr u32 uwp_max_kinds = 96;

		u64 uwp_hash_bytes(const std::vector<u8>& data)
		{
			u64 hash = rpcs3::fnv_seed;
			for (const u8 b : data) hash = rpcs3::hash64(hash, b);
			return hash;
		}
	}

	// Plain C stdio: fs::file stops the program on a read error, and this file is not worth that
	void shader_interpreter::uwp_load_kinds(std::vector<uwp_job>& list)
	{
		const std::string path = uwp_kinds_path();
		std::FILE* f = path.empty() ? nullptr : _wfopen(utf8_to_wchar(path).c_str(), L"rb");

		if (!f)
		{
			return;
		}

		uwp_kinds_header head{};
		std::vector<u8> data;
		bool ok = std::fread(&head, sizeof(head), 1, f) == 1 && head.magic == uwp_kinds_header{}.magic && head.version == uwp_kinds_header{}.version &&
			head.entry_size == sizeof(uwp_kinds_entry) && head.count <= uwp_max_kinds;

		if (ok)
		{
			data.resize(head.count * sizeof(uwp_kinds_entry));
			ok = std::fread(data.data(), 1, data.size(), f) == data.size() && uwp_hash_bytes(data) == head.hash;
		}

		std::fclose(f);

		if (!ok)
		{
			rsx_log.warning("UWP interpreter: the saved kinds of this game are not usable, starting a new list");
			return;
		}

		for (u32 i = 0; i < head.count; i++)
		{
			uwp_kinds_entry entry{};
			std::memcpy(static_cast<void*>(&entry), data.data() + i * sizeof(entry), sizeof(entry));
			list.push_back(uwp_job{ pipeline_key{ entry.compiler_opt, entry.properties }, entry.renderpass_key, get_system_time(), true });
		}

		rsx_log.success("UWP interpreter: building %u kinds this game needed before", head.count);
	}

	void shader_interpreter::uwp_save_kinds(const std::vector<uwp_job>& list)
	{
		const std::string path = uwp_kinds_path();

		if (path.empty())
		{
			return;
		}

		uwp_kinds_header head{};
		head.entry_size = sizeof(uwp_kinds_entry);
		head.count = ::size32(list);

		std::vector<u8> data(list.size() * sizeof(uwp_kinds_entry));
		for (usz i = 0; i < list.size(); i++)
		{
			uwp_kinds_entry entry{ list[i].key.compiler_opt, list[i].renderpass_key, list[i].key.properties };
			std::memcpy(data.data() + i * sizeof(entry), &entry, sizeof(entry));
		}

		head.hash = uwp_hash_bytes(data);

		// A half written file is refused by its hash
		if (std::FILE* f = _wfopen(utf8_to_wchar(path).c_str(), L"wb"))
		{
			std::fwrite(&head, sizeof(head), 1, f);
			std::fwrite(data.data(), 1, data.size(), f);
			std::fclose(f);
		}
	}

	void shader_interpreter::uwp_start_worker()
	{
		if (m_uwp_workers[0])
		{
			return;
		}

		// The vertex shader all of them share takes the longest by far: build it while the game still loads, with a few common kinds.
		// The driver forgets a shader with its last pipeline, so these are kept.
		for (auto& first : uwp_common_pipelines())
		{
			m_uwp_waiting.push_back(std::move(first));
		}

		uwp_load_kinds(m_uwp_needed);
		m_uwp_waiting.insert(m_uwp_waiting.end(), m_uwp_needed.begin(), m_uwp_needed.end());

		for (u32 i = 0; i < 2; i++)
		{
			m_uwp_workers[i] = std::make_unique<named_thread<std::function<void()>>>("RSX.I", [this, i]() { uwp_work(i == 0); });
		}
	}

	void shader_interpreter::uwp_work(bool first)
	{
		if (first && g_uwp_interp_bench)
		{
			uwp_bench();
		}

		while (thread_ctrl::state() != thread_state::aborting)
		{
			uwp_job job{};
			u64 kind = 0;
			bool found = false;
			{
				std::unique_lock lock(m_uwp_mutex);

				for (auto&& asked : m_uwp_jobs.pop_all())
				{
					m_uwp_waiting.push_back(std::move(asked));
				}

				// What only differs in state the driver has no other shader code for takes 1 ms, anything else seconds: those wait.
				// Never the kind the other worker is at, and only one until the vertex shader they share is there.
				auto next = m_uwp_waiting.end();
				if (!m_uwp_kinds.empty() || m_uwp_building.empty())
				{
					const auto free = [&](const uwp_job& j) { return !m_uwp_building.contains(uwp_kind(j.key)); };
					next = std::find_if(m_uwp_waiting.begin(), m_uwp_waiting.end(), [&](const uwp_job& j) { return m_uwp_kinds.contains(uwp_kind(j.key)); });
					if (next == m_uwp_waiting.end())
						next = std::find_if(m_uwp_waiting.begin(), m_uwp_waiting.end(), [&](const uwp_job& j) { return !j.early && free(j); });
					if (next == m_uwp_waiting.end())
						next = std::find_if(m_uwp_waiting.begin(), m_uwp_waiting.end(), free);
				}

				if (next != m_uwp_waiting.end())
				{
					job = std::move(*next);
					m_uwp_waiting.erase(next);
					kind = uwp_kind(job.key);
					if (!m_uwp_kinds.contains(kind)) m_uwp_building.insert(kind);
					found = true;
				}
				else if (m_uwp_waiting.empty() && m_uwp_building.empty() && m_uwp_needed_changed)
				{
					uwp_save_kinds(m_uwp_needed);
					m_uwp_needed_changed = false;
				}
			}

			if (!found)
			{
				thread_ctrl::wait_for(10'000);
				continue;
			}

			const u64 t0 = get_system_time();
			std::shared_ptr<VKVertexProgram> vs;
			std::shared_ptr<VKFragmentProgram> fs;
			{
				std::lock_guard lock(m_uwp_shader_mutex);
				vs = build_vs(job.key.compiler_opt);
				fs = build_fs(job.key.compiler_opt);
			}
			const u64 t1 = get_system_time();

			bool known = false;
			{
				reader_lock lock(m_program_cache_lock);
				known = m_program_cache.contains(job.key);
			}

			std::shared_ptr<glsl::program> program;
			vk::pipeline_props props = job.key.properties;
			props.renderpass_key = job.renderpass_key;

			// Test switches: interp_noss = no sample shading, interp_front = no depth test
			static const bool s_noss = !g_uwp_rsx_flag_dir.empty() && fs::is_file(g_uwp_rsx_flag_dir + "interp_noss");
			static const bool s_front = !g_uwp_rsx_flag_dir.empty() && fs::is_file(g_uwp_rsx_flag_dir + "interp_front");
			if (s_noss) props.state.ms.sampleShadingEnable = VK_FALSE;
			if (s_front && props.state.ms.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT) props.state.ds.depthTestEnable = VK_FALSE, props.state.ds.stencilTestEnable = VK_FALSE, props.state.rs.cullMode = VK_CULL_MODE_NONE;

			if (!known)
			{
				program = vk::get_pipe_compiler()->compile(props,
					vs->shader.get_handle(), fs->shader.get_handle(),
					vk::pipe_compiler::COMPILE_INLINE | vk::pipe_compiler::SEPARATE_SHADER_OBJECTS, {}, vs->uniforms, fs->uniforms);
			}

			const u64 t2 = get_system_time();
			u32 number = 0;
			{
				std::lock_guard lock(m_uwp_mutex);
				m_uwp_building.erase(kind);
				m_uwp_kinds.insert(kind);
				if (known)
				{
					continue;
				}
				number = ++m_uwp_made;
				if (!job.early && program && t2 - t1 > 300'000 && m_uwp_needed.size() < uwp_max_kinds)
				{
					m_uwp_needed.push_back(job);
					m_uwp_needed_changed = true;
				}
			}

			rsx_log.success("UWP interpreter pipeline %u%s: options 0x%x, shaders %.0f ms, pipeline %.0f ms, asked %.0f ms ago%s | pass %llx, prim %d, cull %d, depth %d/%d/%d, stencil %d, bias %d, samples %d, mask %x, blend %d %d>%d",
				number, program ? "" : " FAILED", job.key.compiler_opt, (t1 - t0) / 1000., (t2 - t1) / 1000., (t2 - job.queued_at) / 1000., job.early ? " (early)" : "",
				job.key.properties.renderpass_key, static_cast<int>(props.state.ia.topology), static_cast<int>(props.state.rs.cullMode),
				props.state.ds.depthTestEnable, props.state.ds.depthWriteEnable, static_cast<int>(props.state.ds.depthCompareOp), props.state.ds.stencilTestEnable,
				props.state.rs.depthBiasEnable, static_cast<int>(props.state.ms.rasterizationSamples), props.state.att_state[0].colorWriteMask,
				props.state.att_state[0].blendEnable, static_cast<int>(props.state.att_state[0].srcColorBlendFactor), static_cast<int>(props.state.att_state[0].dstColorBlendFactor));

			std::lock_guard lock(m_program_cache_lock);
			m_program_cache.try_emplace(job.key, pipeline_cache_entry_t{ .flags = 0, .program = std::move(program) });
		}
	}

	// RPCS3 for Game Vault: upstream builds thousands of interpreter pipelines before the game starts (over an hour here).
	// Only the ones a game really asks for are built, in the background; until then the draw is skipped as before.
	glsl::program* shader_interpreter::uwp_try_get(
		const vk::pipeline_props& properties,
		const program_hash_util::vertex_program_utils::vertex_program_metadata& vp_metadata,
		u32 vp_ctrl,
		u32 fp_ctrl,
		u32 fp_info)
	{
		// A program with more registers than there is room for would draw wrong colours, and room for all of them does not work here
		const u32 full = (fp_info >> 16) & 0xFF, half = fp_info >> 24;
		if (full > uwp_large_full || half > uwp_large_half)
		{
			return nullptr;
		}

		// Not emulated by the interpreter
		if (vp_metadata.referenced_textures_mask || (fp_ctrl & (RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING | RSX_SHADER_CONTROL_EMULATE_DEPTH_RANGE)))
		{
			return nullptr;
		}

		// Options that may be on without being needed are always on: fewer shaders to build
		pipeline_key key{};
		key.compiler_opt = COMPILER_OPT_ENABLE_TEXTURES | COMPILER_OPT_ENABLE_KIL | COMPILER_OPT_ENABLE_ROP_REMAP | COMPILER_OPT_ENABLE_FLOW_CTRL | COMPILER_OPT_ENABLE_PACKING;
		if (full > uwp_small_full || half > uwp_small_half) key.compiler_opt |= COMPILER_OPT_ENABLE_LARGE_FS;
		key.properties = properties;
		key.properties.state.cs.pAttachments = nullptr;

		// Close is good enough for the moment it is used
		const auto rounded = [](f32 value) { return std::bit_cast<f32>((std::bit_cast<u32>(value) + (1u << 18)) & ~((1u << 19) - 1)); };
		key.properties.state.rs.depthBiasConstantFactor = rounded(properties.state.rs.depthBiasConstantFactor);
		key.properties.state.rs.depthBiasSlopeFactor = rounded(properties.state.rs.depthBiasSlopeFactor);
		key.properties.renderpass_key = vk::get_renderpass_format_key(properties.renderpass_key);

		// The alpha test and the kind of output register are read by the shader per draw: no kinds of their own.
		if (fp_ctrl & CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT) key.compiler_opt |= COMPILER_OPT_ENABLE_DEPTH_EXPORT;
		if (fp_ctrl & RSX_SHADER_CONTROL_POLYGON_STIPPLE) key.compiler_opt |= COMPILER_OPT_ENABLE_STIPPLING;
		if (vp_ctrl & RSX_SHADER_CONTROL_INSTANCED_CONSTANTS) key.compiler_opt |= COMPILER_OPT_ENABLE_INSTANCING;

		if (m_current_interpreter && m_current_key == key)
		{
			return m_current_interpreter.get();
		}

		{
			reader_lock lock(m_program_cache_lock);

			if (auto found = m_program_cache.find(key); found != m_program_cache.end())
			{
				if (!found->second.program)
				{
					return nullptr; // could not be made
				}

				m_current_interpreter = found->second.program;
				m_current_key = key;
				m_current_pipeline_info_ex = *get_pipeline_info_ex(key.compiler_opt);
				return m_current_interpreter.get();
			}
		}

		if (!m_uwp_asked.insert(key).second)
		{
			return nullptr;
		}

		m_uwp_jobs.push(uwp_job{ key, properties.renderpass_key, get_system_time(), false });

		return nullptr;
	}
#endif

	u32 shader_interpreter::fragment_program_info(const void* ucode, u32 ucode_length)
	{
		// The outputs are read at the end whether the program wrote them or not: r0-r4, h0-h8
		u32 full = 5, half = 9;
		const u32 length = ucode_length / 16;
		const auto words = static_cast<const u32*>(ucode);

		const auto use = [&](u32 index, bool is_half) { auto& count = is_half ? half : full; count = std::max(count, index + 1); };

		for (u32 ip = 0; ip < length; ip++)
		{
			u32 w[4];
			for (u32 i = 0; i < 4; i++)
			{
				const u32 raw = words[ip * 4 + i];
				w[i] = ((raw << 8) & 0xFF00FF00) | ((raw >> 8) & 0x00FF00FF);
			}

			if (w[2] >> 31) // Flow control
			{
				continue;
			}

			if (!(w[0] & (1u << 30)))
			{
				use((w[0] >> 1) & 0x3F, !!(w[0] & 0x80));
			}

			bool has_constant = false;
			for (u32 i = 1; i < 4; i++)
			{
				const u32 type = w[i] & 3;
				if (type == 0) use((w[i] >> 2) & 0x3F, !!(w[i] & 0x100));
				has_constant |= (type == 2);
			}

			ip += has_constant;
		}

		return (length & 0xFFFF) | (std::min(full, 48u) << 16) | (std::min(half, 48u) << 24);
	}

	bool shader_interpreter::is_interpreter(const glsl::program* prog) const
	{
		return prog && prog == m_current_interpreter.get();
	}

	u32 shader_interpreter::get_vertex_instruction_location() const
	{
		return m_current_pipeline_info_ex.vertex_instruction_location;
	}

	u32 shader_interpreter::get_fragment_instruction_location() const
	{
		return m_current_pipeline_info_ex.fragment_instruction_location;
	}

	std::pair<std::shared_ptr<VKVertexProgram>, std::shared_ptr<VKFragmentProgram>> shader_interpreter::get_shaders() const
	{
		const auto vs_opt = m_current_key.compiler_opt & COMPILER_OPT_ALL_VS_MASK;
		const auto fs_opt = m_current_key.compiler_opt & COMPILER_OPT_ALL_FS_MASK;

		std::shared_ptr<VKVertexProgram> vs;
		std::shared_ptr<VKFragmentProgram> fs;

		{
			reader_lock lock(m_vs_shader_cache_lock);
			if (auto found = m_vs_shader_cache.find(vs_opt);
				found != m_vs_shader_cache.end())
			{
				vs = found->second;
			}
		}

		{
			reader_lock lock(m_fs_shader_cache_lock);
			if (auto found = m_fs_shader_cache.find(fs_opt);
				found != m_fs_shader_cache.end())
			{
				fs = found->second;
			}
		}

		return { vs, fs };
	}

	const shader_interpreter::pipeline_info_ex_t* shader_interpreter::get_pipeline_info_ex(u64 compiler_opt)
	{
		if (auto found = m_pipeline_info_cache.find(compiler_opt); found != m_pipeline_info_cache.end())
		{
			return &found->second;
		}

		auto vs_stub = std::make_shared<VKVertexProgram>();
		auto fs_stub = std::make_shared<VKFragmentProgram>();
		const auto vi_location = init(vs_stub, compiler_opt);
		const auto fi_location = init(fs_stub, compiler_opt);

		pipeline_info_ex_t result
		{
			.vertex_instruction_location = vi_location,
			.fragment_instruction_location = fi_location,
			.fragment_textures_location = fi_location + 1
		};

		auto it = m_pipeline_info_cache.insert_or_assign(compiler_opt, result);
		return &it.first->second;
	}

	void shader_interpreter::preload(rsx::shader_loading_dialog* dlg)
	{
		dlg->create(get_localized_string(localized_string_id::RSX_OVERLAYS_COMPILING_SHADERS), get_localized_string(localized_string_id::RSX_OVERLAYS_COMPILING_SHADERS_TITLE));

		// Create some basic pipelines that we'll use to seed the base pipeline queue
		std::vector<vk::pipeline_props> pipe_properties;
		auto pdev = vk::get_current_renderer();

		// Collect format information we intend to use.
		// All formats to cover as many variants as possible
		const auto depth_format = pdev->get_formats_support().d24_unorm_s8 ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
		std::vector<VkFormat> possible_color_formats =
		{
			VK_FORMAT_B8G8R8A8_UNORM,
			VK_FORMAT_R8G8B8A8_UNORM,
			VK_FORMAT_R16G16B16A16_SFLOAT,
			VK_FORMAT_R8G8_UNORM,
			VK_FORMAT_R32_SFLOAT,
			VK_FORMAT_R8_UNORM,

			// These formats are so rarely used, we can skip them and not stutter so badly
			// VK_FORMAT_R5G6B5_UNORM_PACK16,
			// VK_FORMAT_A1R5G5B5_UNORM_PACK16,
			// VK_FORMAT_R32G32B32A32_SFLOAT,
		};

		// How many variants to generate before we allow the user to skip
		u32 min_variants_to_build = 0u;

		for (const auto surface_format : possible_color_formats)
		{
			// Base pipeline - simple color
			vk::pipeline_props base_props{};
			base_props.state.set_attachment_count(1);
			base_props.state.enable_cull_face(VK_CULL_MODE_BACK_BIT);
			base_props.state.set_primitive_type(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
			base_props.state.set_color_mask(0, true, true, true, true);
			base_props.state.set_attachment_count(1);
			base_props.state.enable_depth_bias(true);
			base_props.state.enable_depth_clamp(true);
			base_props.state.enable_depth_bounds_test(pdev->get_depth_bounds_support());
			base_props.renderpass_key = vk::get_renderpass_key(surface_format);
			pipe_properties.push_back(base_props);

			// Add a depth buffer
			base_props.renderpass_key = vk::get_renderpass_key(surface_format, depth_format);
			base_props.state.enable_depth_test(VK_COMPARE_OP_LESS);
			base_props.state.set_depth_mask(true);
			pipe_properties.push_back(base_props);

			// Add more targets. Typical G-buffers are 1-4 color targets + depth.
			for (u8 index = 1; index < 4; ++index)
			{
				base_props.renderpass_key = vk::get_renderpass_key(surface_format, depth_format, index + 1);
				base_props.state.set_attachment_count(index + 1);
				base_props.state.set_color_mask(index, true, true, true, true);
				pipe_properties.push_back(base_props);
			}

			// Add in some blending
			if (surface_format != VK_FORMAT_R32G32B32A32_SFLOAT &&
				surface_format != VK_FORMAT_R32_SFLOAT)
			{
				// Blending not supported for some F32 formats.
				base_props.renderpass_key = vk::get_renderpass_key(surface_format, depth_format);
				base_props.state.set_attachment_count(1);
				base_props.state.enable_blend(0,
					VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
					VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
					VK_BLEND_OP_ADD, VK_BLEND_OP_ADD);
				pipe_properties.push_back(base_props);
			}

			if (!min_variants_to_build)
			{
				min_variants_to_build = ::size32(pipe_properties);
			}
		}

		const auto variants = program_common::interpreter::get_interpreter_variants();
		const u32 limit1 = ::size32(variants.base_pipelines) * ::size32(pipe_properties);
		const u32 limit2 = ::size32(variants.pipelines) * ::size32(pipe_properties);
		dlg->set_limit(0, limit1);
		dlg->set_limit(1, limit2);

		// Map each base pipeline to the full variants that can alias it
		std::unordered_set<u64> base_opts;
		for (const auto& variant : variants.base_pipelines)
		{
			base_opts.insert(variant.first | variant.second);
		}

		std::unordered_map<u64, std::vector<u64>> variant_map;
		for (const auto& variant : variants.pipelines)
		{
			const u64 compat_opt = variant.vs_opts.compatible_shader_opts | variant.fs_opts.compatible_shader_opts;
			const u64 exact_opt = variant.vs_opts.shader_opt | variant.fs_opts.shader_opt;

			if (!base_opts.contains(compat_opt))
			{
				fmt::throw_exception("Invalid interpreter configuration.");
			}

			if (compat_opt != exact_opt)
			{
				variant_map[compat_opt].push_back(exact_opt);
			}
		}

		auto ctr = std::make_shared<atomic_t<u32>>(0);
		for (const auto& props : pipe_properties)
		{
			for (auto& variant : variants.base_pipelines)
			{
				const u64 base_opt = variant.first | variant.second;
				const auto found = variant_map.find(base_opt);
				auto derived_opts = found != variant_map.end() ? found->second : std::vector<u64>{};

				// The callback runs under m_program_cache_lock and may outlive this function if the user skips
				link(props, base_opt, true, [this, ctr, props, derived_opts = std::move(derived_opts)](std::shared_ptr<glsl::program>& prog)
				{
					pipeline_key key{};
					key.properties = props;

					for (const u64 opt : derived_opts)
					{
						// Never replace an existing entry, it is either the same alias or a real pipeline
						key.compiler_opt = opt;
						m_program_cache.try_emplace(key, pipeline_cache_entry_t{ .flags = CACHED_PIPE_UNOPTIMIZED, .program = prog });
					}

					(*ctr)++;
				});
			}
		}

		// It doesn't need to be exact but at least generate enough to cover most of the base pipelines.
		// Even if we miss the pipelines, the driver already saw them, so processing will be fast.
		min_variants_to_build *= ::size32(variants.base_pipelines);

		// Drain the queue.
		do
		{
			std::this_thread::sleep_for(16ms);

			const auto completed = ctr->load();
			dlg->update_msg(0, get_localized_string(localized_string_id::RSX_OVERLAYS_COMPILING_SHADERS_VULKAN, "%u %s %u", completed, get_localized_string(localized_string_id::PROGRESS_DIALOG_OF), limit1));
			dlg->set_value(0, completed);

			if (min_variants_to_build &&
				completed >= min_variants_to_build)
			{
				min_variants_to_build = 0u;
				dlg->enable_hold_to_skip();
			}
		}
		while (ctr->load() < limit1 && thread_ctrl::state() != thread_state::aborting && !dlg->skip_requested());

		dlg->set_value(1, limit2);
		dlg->refresh();
	}
};
