#include "stdafx.h"
#include "VKPipelineCompiler.h"
#include "VKRenderPass.h"
#include "vkutils/device.h"
#include "Utilities/Thread.h"
#include "Utilities/mutex.h"
#include "Utilities/File.h"
#include "Emu/system_config.h"

#include "util/sysinfo.hpp"
#include "Utilities/StrUtil.h"
#include <cstdio>

#include "Emu/Cell/timers.hpp"

#include <functional>
#include <thread>

#ifdef RPCS3_UWP
// Stencil masks and depth bias are baked into the pipelines instead of being dynamic state
// (LocalState/dynamic_stencil_bias turns it off, uwp_main.cpp). Dozen on the Xbox's D3D12
// (no IndependentFrontAndBackStencilRefMask, no DynamicDepthBias) can't make those dynamic: it
// builds a D3D12 PSO per value set at the first draw that uses it, on the RSX thread, which
// stalled Portal 2 for 0.1-4 s at a time. Baked in, the PSO is made when the pipeline is
// created, which is on the async pipeline compiler threads.
bool g_uwp_static_pipeline_state = true;

// Game Vault draw-state test switches (VKPipelineCompiler.h)
std::string g_uwp_rsx_flag_dir;
bool g_uwp_lean_fs = false; // test: pixel shaders without the texture format code (wrong colours)
bool g_uwp_lean_vs = false; // vertex inputs read in one loop instead of one copy of the code per input
bool g_gv_nocull = false, g_gv_nodepth = false, g_gv_noclamp = false;

// Dozen keeps the SPIR-V -> DXIL translation of every pipeline in the VkPipelineCache, which RPCS3
// creates empty at each boot: on the Xbox that is 0.4-1.5 s of CPU per pipeline, ~750 pipelines
// (8 minutes of compile) in a Portal 2 session with warm caches. Kept per game in this file
// (VKGSRender.cpp sets it), loaded at start and saved in the background after new pipelines.
std::string g_uwp_pipeline_cache_path;
// Game Vault 12-31: with the cache on a USB drive one save took 4 s to 40 min, and it was only made every 5 to 10 minutes or at a
// clean stop, so a player who left through the Xbox button built the same shaders again. New pipelines first go to this file on
// the console's own drive (every minute, and when the game goes to the background); it is removed once the USB drive has them.
// Empty when the cache itself is on the console: then the quick save writes the cache file.
std::string g_uwp_pipeline_cache_local;
bool g_uwp_pso_library = false;
bool g_uwp_shader_bg_load = true; // rsx_cache.h
u32 g_uwp_shader_bg_workers = 3;
// Game Vault 12-16 (Twisted Metal: the background build of 5,449 saved pipelines took 350 s and ran on into the match,
// where pipelines the game needed took 0.7-2.6 s each). While the game is played (frames of g_uwp_shader_bg_play_draws
// draws or more) at most g_uwp_shader_bg_play_workers build saved pipelines, and none start one while the game itself
// waits for a pipeline; on menus and loading screens all g_uwp_shader_bg_workers work. LocalState/shader_bg_always = off.
bool g_uwp_shader_bg_yield = true;
// 0 = none while playing: one worker cost Twisted Metal 7.6-8.1 instead of 9.1-9.2 fps in the same scene (1740, 12-16).
u32 g_uwp_shader_bg_play_workers = 0; // LocalState/shader_bg_play_workers, 0-8
u32 g_uwp_shader_bg_play_draws = 400; // LocalState/shader_bg_play_draws (Twisted Metal: menu 340, match 500-2,200)
// Build no more than fit under the pipeline limit, newest first, and evict a few per frame instead of 1/8 of them in one
// frame: 4,494 saved pipelines went over the limit of 4,096, so 513-1,107 were thrown away again within 10 s or so.
bool g_uwp_shader_bg_cap = true; // LocalState/shader_bg_all = off
// Pipelines the game waits for: normal thread priority, on the least busy worker. LocalState/shader_demand_plain = off.
bool g_uwp_shader_demand_first = true;
#endif

namespace vk
{
	// Global list of worker threads
	std::unique_ptr<named_thread_group<pipe_compiler>> g_pipe_compilers;
	int g_num_pipe_compilers = 0;
	atomic_t<int> g_compiler_index{};
	VkPipelineCache g_pipeline_cache = VK_NULL_HANDLE;

#ifdef RPCS3_UWP
	atomic_t<u64> g_uwp_pipelines_created = 0; // VKProgramPipeline.cpp
	static atomic_t<u64> g_uwp_pipelines_saved = 0; // g_uwp_pipelines_created when the cache was loaded or last saved
	static std::unique_ptr<named_thread<std::function<void()>>> g_uwp_cache_saver;

	static atomic_t<u32> g_uwp_demand_pending = 0; // pipelines the game asked for, queued or being built
	static atomic_t<u64> g_uwp_demand_done = 0, g_uwp_demand_us = 0, g_uwp_demand_max_us = 0;
	static atomic_t<u32> g_uwp_bg_active = 0; // saved pipelines being built right now
	static atomic_t<u64> g_uwp_bg_done = 0;
	static atomic_t<u64> g_uwp_play_at = 0; // last frame with many draws

	static bool uwp_playing()
	{
		const u64 at = g_uwp_play_at;
		return at && get_system_time() < at + 3'000'000;
	}

	// Time played while the workers were building pipelines the game asked for. The console gives an app 6 of its 8
	// logical CPUs: two busy workers take 1.6 of them (Bad Company 2: 14 fps without them, 5 with them, for minutes
	// after every start). Past k_uwp_build_first_us the game is marked, and its next start builds the saved pipelines
	// before it begins (rsx_cache.h, load).
	static constexpr u64 k_uwp_build_first_us = 60'000'000;
	static atomic_t<u64> g_uwp_play_building_us = 0;
	static atomic_t<bool> g_uwp_build_first_marked = false;

	// RSXThread.cpp, every flip
	void uwp_pipeline_note_frame(u32 draws)
	{
		if (draws >= g_uwp_shader_bg_play_draws)
		{
			const u64 now = get_system_time();
			const u64 last = g_uwp_play_at.exchange(now);

			if (last && now > last && now - last < 1'000'000 && g_uwp_demand_pending)
				g_uwp_play_building_us += now - last;
		}
	}

	static void uwp_mark_build_first()
	{
		if (g_uwp_play_building_us < k_uwp_build_first_us || g_uwp_pipeline_cache_path.empty() || g_uwp_build_first_marked.exchange(true))
			return;

		const std::string mark = g_uwp_pipeline_cache_path.substr(0, g_uwp_pipeline_cache_path.find_last_of('/') + 1) + "build_first";

		if (!fs::is_file(mark))
		{
			const bool ok = fs::write_file(mark, fs::rewrite, std::string("1"));
			rsx_log.notice("UWP: pipelines were built during %.0f s of play: the next start of this game builds them first (mark %s)", g_uwp_play_building_us / 1e6, ok ? "saved" : "NOT saved");
		}
	}

	static void uwp_demand_done(u64 queued_at)
	{
		const u64 us = get_system_time() - queued_at;
		g_uwp_demand_pending--;
		g_uwp_demand_done++, g_uwp_demand_us += us;
		g_uwp_demand_max_us.fetch_op([&](u64& v) { v = std::max(v, us); });
		uwp_mark_build_first();
	}

	// What the saver does and since when, logged when a stop has to wait for it: on .77 three stops (PS Home,
	// 50 Cent) waited over 10 s for it, one with no new pipeline since its last 67 ms save.
	enum uwp_saver_phase : u32 { uwp_saver_waiting, uwp_saver_getting, uwp_saver_writing, uwp_saver_renaming };
	static atomic_t<u32> g_uwp_saver_phase = uwp_saver_waiting;
	static atomic_t<u64> g_uwp_saver_phase_since = 0;

	static void uwp_saver_set_phase(uwp_saver_phase phase)
	{
		g_uwp_saver_phase_since = get_system_time();
		g_uwp_saver_phase = phase;
	}

	// Game Vault 12-12: a write the stop left running in the background (below). While it runs no other save starts:
	// both would write the same .tmp file.
	static atomic_t<bool> g_uwp_background_write{false};

	static shared_mutex g_uwp_cache_use; // the quick save against the end of the cache object
	static atomic_t<u64> g_uwp_pipelines_quick_saved = 0;

	static std::vector<u8> uwp_get_pipeline_cache_data()
	{
		std::vector<u8> data;

		for (int attempt = 0; attempt < 3; attempt++)
		{
			usz size = 0;
			if (vkGetPipelineCacheData(*g_render_device, g_pipeline_cache, &size, nullptr) != VK_SUCCESS || !size)
				return {};

			if (size > 512ull << 20)
			{
				rsx_log.error("UWP: pipeline cache is %u MB, not saving it", size >> 20);
				return {};
			}

			// Room for pipelines that finish between the two calls
			data.resize(size + (size >> 4));
			size = data.size();

			if (const VkResult r = vkGetPipelineCacheData(*g_render_device, g_pipeline_cache, &size, data.data()); r == VK_SUCCESS)
			{
				data.resize(size);
				return data;
			}
		}

		return {};
	}

	static atomic_t<bool> g_uwp_quick_writing{false}; // one quick save at a time; its file is written without any lock

	// In pieces, each one on the drive before the next: one write of 8 MB and more took minutes on the Xbox, on the console's own
	// drive as well (323 s in WipEout HD Fury, never done in Bad Company 2, 12-31), and a stuck one also keeps the app from ending.
	static bool uwp_write_in_pieces(const fs::file& out, const std::vector<u8>& data, u64& slowest)
	{
		constexpr usz piece = 256 * 1024;

		for (usz at = 0; at < data.size(); at += piece)
		{
			const u64 start = get_system_time();
			const usz size = std::min(piece, data.size() - at);
			if (out.write(data.data() + at, size) != size)
				return false;
			out.sync();
			slowest = std::max(slowest, get_system_time() - start);
		}

		return true;
	}

	// Any thread, also while the console suspends the app. The file is written by a thread of its own and nobody waits longer
	// than max_wait_ms for it: in 0.1.35.1889 a close waited for a stuck write and RPCS3 hung.
	void uwp_quick_save_pipeline_cache(u32 max_wait_ms)
	{
		const u64 start = get_system_time();
		const auto wait = [&]()
		{
			while (g_uwp_quick_writing && get_system_time() - start < max_wait_ms * 1000ull)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
		};

		if (g_uwp_quick_writing.exchange(true))
		{
			wait();
			return;
		}

		u64 count = 0;
		std::string path;
		std::vector<u8> data;
		bool is_cache_file = false;
		{
			std::lock_guard lock(g_uwp_cache_use);

			count = g_uwp_pipelines_created;
			if (g_pipeline_cache && !g_uwp_pipeline_cache_path.empty() && count != g_uwp_pipelines_quick_saved && count != g_uwp_pipelines_saved)
			{
				is_cache_file = g_uwp_pipeline_cache_local.empty();
				path = is_cache_file ? g_uwp_pipeline_cache_path : g_uwp_pipeline_cache_local;
				data = uwp_get_pipeline_cache_data();
			}
		}

		if (data.empty())
		{
			g_uwp_quick_writing = false;
			return;
		}

		std::thread([data = std::move(data), count, start, path, is_cache_file]()
		{
			const std::string tmp = path + ".new";
			u64 slowest = 0;
			bool written = false;
			if (fs::file out{tmp, fs::rewrite})
			{
				written = uwp_write_in_pieces(out, data, slowest);
			}

			// A full save may have overtaken this one
			const bool old = g_uwp_pipelines_saved >= count;
			if (written && !old && fs::rename(tmp, path, true))
			{
				g_uwp_pipelines_quick_saved = count;
				if (is_cache_file)
					g_uwp_pipelines_saved = count;
				const u64 took = get_system_time() - start;
				(took >= 5'000'000 ? rsx_log.warning : rsx_log.notice)("UWP: quick save of the pipeline cache (%u KB, %u pipelines made this session) in %.0f ms, slowest piece %.0f ms",
					data.size() >> 10, count, took / 1000., slowest / 1000.);
			}
			else
			{
				const fs::error why = fs::g_tls_error;
				fs::remove_file(tmp);
				static atomic_t<u32> s_said = 0;
				if (!old && s_said++ < 3)
					rsx_log.warning("UWP: quick save of the pipeline cache failed (%s)", why);
			}

			g_uwp_quick_writing = false;
		}).detach();

		wait();
	}

	static void uwp_write_pipeline_cache(const std::vector<u8>& data, u64 count, u64 start, u64 got, const std::string& path)
	{
		const std::string tmp = path + ".tmp";
		uwp_saver_set_phase(uwp_saver_writing);
		// Not fs::write_file: on a full drive it ended the emulator (Tekken Tag Tournament 2, 12-22). Whole or not at all.
		bool written = false;
		if (fs::file out{tmp, fs::rewrite})
		{
			u64 slowest = 0;
			written = uwp_write_in_pieces(out, data, slowest);
		}
		if (!written)
		{
			const fs::error why = fs::g_tls_error;
			fs::remove_file(tmp);
			fs::g_tls_error = why;
		}
		const auto wrote = get_system_time();
		uwp_saver_set_phase(uwp_saver_renaming);
		if (written && fs::rename(tmp, path, true))
		{
			g_uwp_pipelines_saved = count;
			const auto end = get_system_time();
			{
				// The quick copy is no longer needed, unless it is newer or belongs to the next game by now
				std::lock_guard lock(g_uwp_cache_use);
				if (path == g_uwp_pipeline_cache_path && !g_uwp_pipeline_cache_local.empty() && g_uwp_pipelines_quick_saved <= count)
					fs::remove_file(g_uwp_pipeline_cache_local);
			}
			const auto log = end - start >= 1'000'000 ? &rsx_log.warning : &rsx_log.notice;
			(*log)("UWP: saved the pipeline cache (%u KB, %u pipelines made this session) in %.0f ms (%.0f ms getting it, %.0f ms writing it, %.0f ms renaming it)",
				data.size() >> 10, count, (end - start) / 1000., (got - start) / 1000., (wrote - got) / 1000., (end - wrote) / 1000.);
		}
		else
			rsx_log.error("UWP: could not save the pipeline cache to %s (%s, after %.0f ms)", path, fs::g_tls_error, (get_system_time() - got) / 1000.);
		uwp_saver_set_phase(uwp_saver_waiting);
	}

	// at_stop: the last save when the game stops, on the RSX thread. The data is taken at once (~10 ms) but the file
	// is written on its own thread, and the stop waits for it at most 2 s: on 1715 a Mortal Kombat stop waited 81 s
	// for a 37 MB write to the USB drive, and RPCS3 showed "Stopping emulator took too long".
	static void uwp_save_pipeline_cache(bool at_stop = false)
	{
		if (g_uwp_background_write)
		{
			rsx_log.warning("UWP: pipeline cache not saved: the last save is still writing in the background");
			return;
		}

		const auto start = get_system_time();
		const u64 count = g_uwp_pipelines_created;
		uwp_saver_set_phase(uwp_saver_getting);
		std::vector<u8> data = uwp_get_pipeline_cache_data();

		if (data.empty())
			return;

		// Timed apart: most saves take 0.1-0.3 s, but some took 7 s, 34 s (F1) and 254 s (Portal 2, with
		// the cache on a USB drive), and a stop waits for a save that is running. On 0.1.35.0 one write
		// took 969 s (GTA V, 11 MB) and a Portal 2 stop waited 173 s+ on one, so write and rename are timed
		// apart too. From here on only local copies are used: a stop may leave this thread writing.
		const auto got = get_system_time();
		const std::string path = g_uwp_pipeline_cache_path;

		if (!at_stop)
		{
			uwp_write_pipeline_cache(data, count, start, got, path);
			return;
		}

		g_uwp_background_write = true;
		auto done = std::make_shared<atomic_t<bool>>(false);
		std::thread([data = std::move(data), count, start, got, path, done]()
		{
			uwp_write_pipeline_cache(data, count, start, got, path);
			*done = true;
			g_uwp_background_write = false;
		}).detach();

		while (!*done && get_system_time() - got < 2'000'000)
			std::this_thread::sleep_for(std::chrono::milliseconds(5));

		if (!*done)
			rsx_log.warning("UWP: the last pipeline cache save (%u pipelines) is slow to write; the stop goes on and it finishes in the background", count);
	}

	static const char* uwp_saver_phase_name(u32 phase)
	{
		switch (phase)
		{
		case uwp_saver_getting: return "getting the cache data";
		case uwp_saver_writing: return "writing the file";
		case uwp_saver_renaming: return "renaming the file";
		default: return "waiting";
		}
	}
#endif

	pipe_compiler::pipe_compiler()
	{
		// TODO: Initialize workqueue
	}

	pipe_compiler::~pipe_compiler()
	{
		// TODO: Destroy and do cleanup
		m_pipeline_cache = VK_NULL_HANDLE;
	}

	void pipe_compiler::initialize(const vk::render_device* pdev, VkPipelineCache pipeline_cache)
	{
		m_device = pdev;
		m_pipeline_cache = pipeline_cache;
	}

	void pipe_compiler::operator()()
	{
#ifdef RPCS3_UWP
		thread_ctrl::scoped_priority low_prio(g_uwp_shader_demand_first ? 0 : -1);
#else
		thread_ctrl::scoped_priority low_prio(-1);
#endif

		while (thread_ctrl::state() != thread_state::aborting)
		{
			for (auto&& job : m_work_queue.pop_all())
			{
				if (thread_ctrl::state() == thread_state::aborting)
				{
					break;
				}

#ifdef RPCS3_UWP
				struct uwp_job_scope
				{
					pipe_compiler& owner;
					const u64 queued_at;
					~uwp_job_scope() { owner.uwp_pending--; uwp_demand_done(queued_at); }
				} uwp_job{*this, job.uwp_queued_at};
#endif

				if (!job.is_graphics_job)
				{
					auto compiled = int_compile_compute_pipe(job.compute_data, job.inputs, job.flags);
					job.callback_func(compiled);
					continue;
				}

				if (job.create_info_func)
				{
					auto compiled = int_compile_graphics_pipe(job.create_info_func, job.inputs, {}, job.flags);
					job.callback_func(compiled);
					continue;
				}

#ifdef RPCS3_UWP
				if (job.deferred_shaders[0])
				{
					job.graphics_modules[0] = job.deferred_shaders[0]->compile_once();
					job.graphics_modules[1] = job.deferred_shaders[1]->compile_once();
				}
#endif
				auto compiled = int_compile_graphics_pipe(job.graphics_data, job.graphics_modules, job.inputs, {}, job.flags);
				job.callback_func(compiled);
			}

			thread_ctrl::wait_on(m_work_queue);
		}
	}

	std::unique_ptr<glsl::program> pipe_compiler::int_compile_compute_pipe(
		const VkComputePipelineCreateInfo& create_info,
		const std::vector<glsl::program_input>& cs_inputs,
		op_flags flags)
	{
		auto program = std::make_unique<glsl::program>(*m_device, create_info, cs_inputs);
		program->link(m_pipeline_cache, flags & SEPARATE_SHADER_OBJECTS);
		return program;
	}

	std::unique_ptr<glsl::program> pipe_compiler::int_compile_graphics_pipe(
		const VkGraphicsPipelineCreateInfo& create_info,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs,
		op_flags flags)
	{
		auto program = std::make_unique<glsl::program>(*m_device, create_info, vs_inputs, fs_inputs);
		program->link(m_pipeline_cache, flags & SEPARATE_SHADER_OBJECTS, !!(flags & MAY_FAIL));
#ifdef RPCS3_UWP
		if (!program->linked())
		{
			static atomic_t<u32> s_failed = 0;
			if (const u32 n = ++s_failed; n <= 20 || (n & (n - 1)) == 0)
				rsx_log.error("UWP: a graphics pipeline could not be made, its draws are skipped (%u so far)", n);
			return {};
		}
#endif
		return program;
	}

	std::unique_ptr<glsl::program> pipe_compiler::int_compile_graphics_pipe(
		const vk::pipeline_props &create_info,
		VkShaderModule modules[2],
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs,
		op_flags flags)
	{
		VkPipelineShaderStageCreateInfo shader_stages[2] = {};
		shader_stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		shader_stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
		shader_stages[0].module = modules[0];
		shader_stages[0].pName = "main";

		shader_stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		shader_stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
		shader_stages[1].module = modules[1];
		shader_stages[1].pName = "main";

		std::vector<VkDynamicState> dynamic_state_descriptors;
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_VIEWPORT);
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_SCISSOR);
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_LINE_WIDTH);
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_BLEND_CONSTANTS);
#ifdef RPCS3_UWP
		if (!g_uwp_static_pipeline_state)
#endif
		{
			dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK);
			dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_STENCIL_WRITE_MASK);
		}
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_STENCIL_REFERENCE);
#ifdef RPCS3_UWP
		if (!g_uwp_static_pipeline_state)
#endif
		dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_DEPTH_BIAS);

		auto pdss = &create_info.state.ds;
		VkPipelineDepthStencilStateCreateInfo ds2;
		if (g_render_device->get_depth_bounds_support()) [[likely]]
		{
			dynamic_state_descriptors.push_back(VK_DYNAMIC_STATE_DEPTH_BOUNDS);
		}
		else if (pdss->depthBoundsTestEnable)
		{
			rsx_log.warning("Depth bounds test is enabled in the pipeline object but not supported by the current driver.");

			ds2 = *pdss;
			pdss = &ds2;
			ds2.depthBoundsTestEnable = VK_FALSE;
		}

		VkPipelineDynamicStateCreateInfo dynamic_state_info = {};
		dynamic_state_info.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
		dynamic_state_info.pDynamicStates = dynamic_state_descriptors.data();
		dynamic_state_info.dynamicStateCount = ::size32(dynamic_state_descriptors);

		VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };

		VkPipelineViewportStateCreateInfo vp = {};
		vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
		vp.viewportCount = 1;
		vp.scissorCount = 1;

		auto pmss = &create_info.state.ms;
		VkPipelineMultisampleStateCreateInfo ms2;
		ensure(pmss->rasterizationSamples == VkSampleCountFlagBits((create_info.renderpass_key >> 16) & 0xF)); // "Multisample state mismatch!"

		if (pmss->rasterizationSamples != VK_SAMPLE_COUNT_1_BIT || pmss->sampleShadingEnable) [[unlikely]]
		{
			ms2 = *pmss;
			pmss = &ms2;

			if (ms2.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT)
			{
				// Update the sample mask pointer
				ms2.pSampleMask = &create_info.state.temp_storage.msaa_sample_mask;
			}

			if (g_cfg.video.antialiasing_level == msaa_level::none && ms2.sampleShadingEnable)
			{
				// Do not compile with MSAA enabled if multisampling is disabled
				rsx_log.warning("MSAA is disabled globally but a shader with multi-sampling enabled was submitted for compilation.");
				ms2.sampleShadingEnable = VK_FALSE;
			}
		}

		// Rebase pointers from pipeline structure in case it is moved/copied
		VkPipelineColorBlendStateCreateInfo cs = create_info.state.cs;
		cs.pAttachments = create_info.state.att_state;

		VkPipelineRasterizationStateCreateInfo rs = create_info.state.rs;
		VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking_vertex_state{};
		if (flags & USE_LAST_PROVOKING_VERTEX)
		{
			ensure(m_device->get_provoking_vertex_last_support());
			provoking_vertex_state.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT;
			provoking_vertex_state.pNext = rs.pNext;
			provoking_vertex_state.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
			rs.pNext = &provoking_vertex_state;
		}

		VkGraphicsPipelineCreateInfo info = {};
		info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		info.pVertexInputState = &vi;
		info.pInputAssemblyState = &create_info.state.ia;
		info.pRasterizationState = &rs;
		info.pColorBlendState = &cs;
		info.pMultisampleState = pmss;
		info.pViewportState = &vp;
		info.pDepthStencilState = pdss;
		info.stageCount = 2;
		info.pStages = shader_stages;
		info.pDynamicState = &dynamic_state_info;
		info.layout = VK_NULL_HANDLE;
		info.basePipelineIndex = -1;
		info.basePipelineHandle = VK_NULL_HANDLE;
		info.renderPass = vk::get_renderpass(*m_device, create_info.renderpass_key);

		// Game shaders: every caller of this one handles a missing program
		return int_compile_graphics_pipe(info, vs_inputs, fs_inputs, flags | MAY_FAIL);
	}

	std::unique_ptr<glsl::program> pipe_compiler::int_compile_graphics_pipe(
		graphics_pipe_create_callback_t pipe_info_create_fn,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs,
		op_flags flags)
	{
		VkGraphicsPipelineCreateInfo create_info = pipe_info_create_fn();
		return int_compile_graphics_pipe(create_info, vs_inputs, fs_inputs, flags);
	}

	std::unique_ptr<glsl::program> pipe_compiler::compile(
		const VkComputePipelineCreateInfo& create_info,
		op_flags flags, callback_t callback,
		const std::vector<glsl::program_input>& cs_inputs)
	{
		if (flags & COMPILE_INLINE)
		{
			return int_compile_compute_pipe(create_info, cs_inputs, flags);
		}

#ifdef RPCS3_UWP
		uwp_pending++, g_uwp_demand_pending++;
#endif
		m_work_queue.push(create_info, cs_inputs, flags, callback);
		return {};
	}

	std::unique_ptr<glsl::program> pipe_compiler::compile(
		const VkGraphicsPipelineCreateInfo& create_info,
		op_flags flags, callback_t /*callback*/,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs)
	{
		// It is very inefficient to defer this as all pointers need to be saved
		ensure(flags & COMPILE_INLINE, "Asynchronous compilation is not allowed for raw graphics pipeline input");
		return int_compile_graphics_pipe(create_info, vs_inputs, fs_inputs, flags);
	}

	std::unique_ptr<glsl::program> pipe_compiler::compile(
		const vk::pipeline_props &create_info,
		VkShaderModule vs,
		VkShaderModule fs,
		op_flags flags, callback_t callback,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs)
	{
		VkShaderModule modules[] = { vs, fs };
		if (flags & COMPILE_INLINE)
		{
			return int_compile_graphics_pipe(create_info, modules, vs_inputs, fs_inputs, flags);
		}

#ifdef RPCS3_UWP
		uwp_pending++, g_uwp_demand_pending++;
#endif
		m_work_queue.push(create_info, modules, vs_inputs, fs_inputs, flags, callback);
		return {};
	}

#ifdef RPCS3_UWP
	std::unique_ptr<glsl::program> pipe_compiler::compile(
		const vk::pipeline_props& create_info,
		glsl::shader* vs,
		glsl::shader* fs,
		op_flags flags, callback_t callback,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs)
	{
		if (flags & COMPILE_INLINE)
		{
			VkShaderModule modules[] = { vs->compile_once(), fs->compile_once() };
			return int_compile_graphics_pipe(create_info, modules, vs_inputs, fs_inputs, flags);
		}

		glsl::shader* shaders[] = { vs, fs };
#ifdef RPCS3_UWP
		uwp_pending++, g_uwp_demand_pending++;
#endif
		m_work_queue.push(create_info, shaders, vs_inputs, fs_inputs, flags, callback);
		return {};
	}
#endif

	std::unique_ptr<glsl::program> pipe_compiler::compile(
		graphics_pipe_create_callback_t get_create_info,
		op_flags flags, callback_t callback,
		const std::vector<glsl::program_input>& vs_inputs,
		const std::vector<glsl::program_input>& fs_inputs)
	{
		if (flags & COMPILE_INLINE)
		{
			return int_compile_graphics_pipe(get_create_info, vs_inputs, fs_inputs, flags);
		}

#ifdef RPCS3_UWP
		uwp_pending++, g_uwp_demand_pending++;
#endif
		m_work_queue.push(get_create_info, vs_inputs, fs_inputs, flags, callback);
		return {};
	}

	int decay_num_worker_threads(int num_worker_threads)
	{
		if (num_worker_threads <= 0)
		{
			// Select a conservative but modern default for async pipeline compilation.
			// Older heuristics topped out too early on high-core CPUs and left large
			// shader bursts queued longer than necessary.
			const auto hw_threads = utils::get_thread_count();

			if (hw_threads >= 24)
			{
				num_worker_threads = 12;
			}
			else if (hw_threads >= 16)
			{
				num_worker_threads = 8;
			}
			else if (hw_threads > 12)
			{
				num_worker_threads = 6;
			}
			else if (hw_threads > 8)
			{
				num_worker_threads = 4;
			}
			else if (hw_threads == 8)
			{
				num_worker_threads = 2;
			}
			else
			{
				num_worker_threads = 1;
			}

			rsx_log.notice("Async pipeline compiler auto-selected %d worker(s) for %u host thread(s).",
				num_worker_threads, hw_threads);
		}

		return num_worker_threads;
	}

	void initialize_pipe_compiler(int num_worker_threads, VkPipelineCache pipe_cache)
	{
		num_worker_threads = decay_num_worker_threads(num_worker_threads);

		ensure(num_worker_threads >= 1);
		ensure(g_render_device); // "Cannot initialize pipe compiler before creating a logical device"

		// Create the shared pipeline cache
		if (!pipe_cache)
		{
			VkPipelineCacheCreateInfo drv_cache_info{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
#ifdef RPCS3_UWP
			std::vector<u8> initial;
			// A cache file that can't be read (a player's PES 2009, 12-03: "Incorrect function" from the drive) used to
			// stop the game before its first frame: it is skipped and the game starts with an empty cache.
			// Plain C stdio here: RPCS3's fs::file stops the program on a read error, and this file has no exceptions.
			std::string from = g_uwp_pipeline_cache_path;
			if (!g_uwp_pipeline_cache_local.empty())
			{
				// A cache only grows: a quick copy smaller than the file on the drive is an old one
				fs::stat_t quick{}, usual{};
				if (fs::get_stat(g_uwp_pipeline_cache_local, quick) && !quick.is_directory)
				{
					if (!fs::get_stat(from, usual) || quick.size >= usual.size)
						from = g_uwp_pipeline_cache_local;
					else
						fs::remove_file(g_uwp_pipeline_cache_local);
				}
			}
			if (!from.empty())
			{
				if (std::FILE* cf = _wfopen(utf8_to_wchar(from).c_str(), L"rb"))
				{
					if (std::fseek(cf, 0, SEEK_END) == 0)
					{
						const long len = std::ftell(cf);
						if (len > 0 && std::fseek(cf, 0, SEEK_SET) == 0)
						{
							initial.resize(static_cast<usz>(len));
							if (std::fread(initial.data(), 1, initial.size(), cf) != initial.size())
							{
								rsx_log.error("UWP: could not read the saved pipeline cache %s, starting empty", from);
								initial.clear();
							}
						}
					}
					std::fclose(cf);
				}
			}
			drv_cache_info.initialDataSize = initial.size();
			drv_cache_info.pInitialData = initial.data();

			if (vkCreatePipelineCache(*g_render_device, &drv_cache_info, nullptr, &g_pipeline_cache) != VK_SUCCESS && !initial.empty())
			{
				rsx_log.error("UWP: the driver refused the saved pipeline cache, starting empty");
				drv_cache_info.initialDataSize = 0;
				drv_cache_info.pInitialData = nullptr;
				vkCreatePipelineCache(*g_render_device, &drv_cache_info, nullptr, &g_pipeline_cache);
			}

			rsx_log.notice("UWP: pipeline cache: loaded %u KB from %s", initial.size() >> 10, from.empty() ? "(no game)" : from);

			if (g_pipeline_cache && !g_uwp_pipeline_cache_path.empty())
			{
				g_uwp_pipelines_saved = g_uwp_pipelines_created.load();
				g_uwp_pipelines_quick_saved = g_uwp_pipelines_created.load();
				uwp_saver_set_phase(uwp_saver_waiting);

				// Spartan: every save rewrites the whole file (28-39 MB for J-Stars Victory VS+), usually on the
				// USB stick the game's ISO is read from; there one save took 4 s to 13 min. So save at most every
				// 5 minutes, after 10 s without a new pipeline, or every 10 minutes while they keep coming
				// (emelin: 10 s / every minute). The save at stop below is unchanged.
				g_uwp_cache_saver = std::make_unique<named_thread<std::function<void()>>>("VK Pipeline Cache Saver", []()
				{
					u64 saved = g_uwp_pipelines_created, seen = saved, last_save = get_system_time();
					u64 last_check = get_system_time(), last_quick = last_check;

					while (thread_ctrl::state() != thread_state::aborting)
					{
						// Checked every 250 ms instead of one 10 s wait: a 50 Cent stop on .77 waited over 12.9 s
						// for an idle saver (no new pipeline since its last save), past its own 10 s timeout.
						thread_ctrl::wait_for(250'000);

						if (thread_ctrl::state() == thread_state::aborting)
							break;

						if (get_system_time() - last_check < 10'000'000)
							continue;

						last_check = get_system_time();

						const u64 now_count = g_uwp_pipelines_created;
						const bool quiet = now_count == seen;
						seen = now_count;

						if (const u64 since = get_system_time() - last_quick; now_count != g_uwp_pipelines_quick_saved && ((quiet && since >= 60'000'000) || since >= 180'000'000))
						{
							uwp_quick_save_pipeline_cache(0);
							last_quick = get_system_time();
						}

						const u64 since_save = get_system_time() - last_save;
						if (now_count != saved && ((quiet && since_save >= 300'000'000) || since_save >= 600'000'000))
						{
							uwp_save_pipeline_cache();
							uwp_saver_set_phase(uwp_saver_waiting);
							saved = now_count;
							last_save = get_system_time();
						}
					}
				});
			}
#else
			vkCreatePipelineCache(*g_render_device, &drv_cache_info, nullptr, &g_pipeline_cache);
#endif
		}
		else
		{
			g_pipeline_cache = pipe_cache;
		}

		// Create the thread pool
#ifdef RPCS3_UWP
		g_uwp_demand_pending = 0; // jobs dropped at the last stop
#endif
		g_pipe_compilers = std::make_unique<named_thread_group<pipe_compiler>>("RSX.W", num_worker_threads);
		g_num_pipe_compilers = num_worker_threads;

		// Initialize the workers. At least one inline compiler shall exist (doesn't actually run)
		for (pipe_compiler& compiler : *g_pipe_compilers.get())
		{
			compiler.initialize(g_render_device, g_pipeline_cache);
		}
	}

	void resize_pipe_compiler(int num_worker_threads)
	{
		num_worker_threads = decay_num_worker_threads(num_worker_threads);
		if (static_cast<u32>(num_worker_threads) <= g_pipe_compilers->size())
		{
			// Just lie about how many compilers we have
			g_num_pipe_compilers = num_worker_threads;
			return;
		}

		// We need a bigger thread pool. Very unlikely but provided for correctness.
		g_pipe_compilers.reset();
		g_num_pipe_compilers = 0;

		initialize_pipe_compiler(num_worker_threads, g_pipeline_cache);
	}

	void destroy_pipe_compiler()
	{
		if (g_pipe_compilers)
		{
			// Abort all workers first, otherwise each worker is only aborted when it is joined, while the others keep compiling.
			for (auto& thread : *g_pipe_compilers)
			{
				thread = thread_state::aborting;
			}
		}

		g_pipe_compilers.reset();

#ifdef RPCS3_UWP
		if (g_uwp_cache_saver)
		{
			uwp_quick_save_pipeline_cache(1500);
			const bool quick_stuck = g_uwp_quick_writing && g_uwp_pipeline_cache_local.empty();
			if (g_uwp_quick_writing)
				rsx_log.warning("UWP: the quick save of the pipeline cache is slow to write; the stop goes on and it finishes in the background");
			const u64 stop_start = get_system_time();
			const u32 phase = g_uwp_saver_phase;
			rsx_log.notice("UWP: stopping the pipeline cache saver (%s for %.0f ms)", uwp_saver_phase_name(phase), (stop_start - g_uwp_saver_phase_since) / 1000.);

			// A file write on the USB drive can hang for minutes (969 s in GTA V, 173 s+ in a Portal 2 stop
			// that the player then ended from Xbox Home). Give it 2 s, then let it finish in the background:
			// it only uses its own copies by then, and the tmp file + rename keeps the old cache intact if
			// the app ends first.
			const auto in_file_io = [] { const u32 p = g_uwp_saver_phase; return p == uwp_saver_writing || p == uwp_saver_renaming; };
			while (in_file_io() && get_system_time() - stop_start < 2'000'000)
				std::this_thread::sleep_for(std::chrono::milliseconds(10));

			bool left_running = false;
			if (in_file_io())
			{
				rsx_log.warning("UWP: the pipeline cache saver is stuck %s (%.0f ms), leaving it to finish in the background",
					uwp_saver_phase_name(g_uwp_saver_phase), (get_system_time() - g_uwp_saver_phase_since) / 1000.);
				*g_uwp_cache_saver = thread_state::aborting; // ends its loop after this save, without a join
				(void)g_uwp_cache_saver.release(); // never joined or freed; the thread ends on its own
				left_running = true;
			}
			else
			{
				g_uwp_cache_saver.reset();
			}

			if (const u64 took = get_system_time() - stop_start; took >= 1'000'000)
				rsx_log.warning("UWP: the pipeline cache saver took %.0f ms to stop", took / 1000.);

			// Not again when the saver already wrote everything: the stop waits for this save. Not either
			// while a write still hangs: this one would wait on the same drive.
			if (!left_running && !quick_stuck && g_pipeline_cache && g_uwp_pipelines_created != g_uwp_pipelines_saved)
				uwp_save_pipeline_cache(true);
		}
#endif

#ifdef RPCS3_UWP
		std::lock_guard cache_lock(g_uwp_cache_use);
#endif
		if (g_pipeline_cache)
		{
			vkDestroyPipelineCache(*g_render_device, g_pipeline_cache, nullptr);
			g_pipeline_cache = VK_NULL_HANDLE;
		}
	}

	pipe_compiler* get_pipe_compiler()
	{
		ensure(g_pipe_compilers);
		int thread_index = g_compiler_index++;

#ifdef RPCS3_UWP
		// In turn, a new pipeline could queue behind a 2.6 s one while the other worker had nothing to do
		if (g_uwp_shader_demand_first)
		{
			pipe_compiler* best = nullptr;
			for (int i = 0; i < g_num_pipe_compilers; i++)
			{
				pipe_compiler* c = g_pipe_compilers.get()->begin() + ((thread_index + i) % g_num_pipe_compilers);
				if (!best || c->uwp_pending.load() < best->uwp_pending.load())
					best = c;
			}
			return best;
		}
#endif

		return g_pipe_compilers.get()->begin() + (thread_index % g_num_pipe_compilers);
	}
}

#ifdef RPCS3_UWP
// rsx_cache.h: may a background worker start one more saved pipeline now? If so, uwp_shader_bg_leave follows it.
bool uwp_shader_bg_try_enter()
{
	if (!g_uwp_shader_bg_yield)
	{
		vk::g_uwp_bg_active++;
		return true;
	}

	if (vk::g_uwp_demand_pending)
		return false;

	const bool playing = vk::uwp_playing();
	const u32 mode = playing ? 2 : 1;
	static atomic_t<u32> s_mode = 0;

	if (s_mode.exchange(mode) != mode)
		rsx_log.notice("UWP: background pipeline build: %s (%u built so far)", playing ? fmt::format("the game is played, up to %u workers", g_uwp_shader_bg_play_workers) : std::string("menu or loading, all workers"), vk::g_uwp_bg_done.load());

	const u32 allowed = playing ? g_uwp_shader_bg_play_workers : 8;
	return vk::g_uwp_bg_active.fetch_op([&](u32& v)
	{
		if (v >= allowed)
			return false;
		v++;
		return true;
	}).second;
}

void uwp_shader_bg_leave()
{
	vk::g_uwp_bg_active--;
	vk::g_uwp_bg_done++;
}

// Frames with many draws within the last 3 s (uwp_main.cpp keeps slow checks out of the gameplay)
bool uwp_game_is_played()
{
	return vk::uwp_playing();
}

// Hand-off timing (lv2.cpp): what the pipeline workers are doing; reset = the 10 s line, with totals since the last one
std::string uwp_pipeline_queue_text(bool reset)
{
	std::string text = fmt::format("pipelines: the game waits for %u, background building %u%s", vk::g_uwp_demand_pending.load(), vk::g_uwp_bg_active.load(), vk::uwp_playing() ? "" : " (not in play)");
	if (reset)
	{
		const u64 n = vk::g_uwp_demand_done.exchange(0), us = vk::g_uwp_demand_us.exchange(0), top = vk::g_uwp_demand_max_us.exchange(0);
		fmt::append(text, ", %u asked for by the game done (request to ready %.0f ms average, %.0f ms longest), %u from the background build in total", n, us / 1000. / std::max<u64>(n, 1), top / 1000., vk::g_uwp_bg_done.load());
	}
	return text;
}
#endif
