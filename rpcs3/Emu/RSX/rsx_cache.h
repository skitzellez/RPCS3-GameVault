#pragma once
#include "../system_config.h"
#include "Utilities/File.h"
#include "Utilities/lockless.h"
#include "Utilities/Thread.h"
#include "Common/bitfield.hpp"
#include "Common/unordered_map.hpp"
#include "Emu/System.h"
#include "Emu/cache_utils.hpp"
#include "Emu/Cell/timers.hpp"
#include "Emu/Memory/vm.h"
#include "Emu/RSX/Program/RSXVertexProgram.h"
#include "Emu/RSX/Program/RSXFragmentProgram.h"
#include "Overlays/Shaders/shader_loading_dialog.h"

#include <algorithm>
#include <chrono>

#include "util/sysinfo.hpp"
#include "util/fnv_hash.hpp"

#ifdef RPCS3_UWP
// RPCS3 for Game Vault: shaders other players shared for this game, taken before the cache is read (uwp/app/uwp_shader_share.cpp)
namespace uwp_shader_share { void on_cache_load(const std::string& root_path, const std::string& pipeline_class, const std::string& version); }

// RPCS3 for Game Vault: the pipelines saved on disk are built in the background while the game already runs
// (Twisted Metal waited 78 s at every start for 4,527 of them). uwp_main.cpp sets these.
extern bool g_uwp_shader_bg_load;   // LocalState/shader_preload_wait turns it off (the old wait at boot)
extern u32 g_uwp_shader_bg_workers; // LocalState/shader_bg_workers, 1-8 (default 3)
extern bool g_uwp_shader_bg_cap;    // LocalState/shader_bg_all turns it off
extern u32 g_uwp_pipeline_limit;    // VKPresent.cpp
bool uwp_shader_bg_try_enter();     // VKPipelineCompiler.cpp: room for one more background pipeline right now?
void uwp_shader_bg_leave();

namespace rsx
{
	// Progress dialog that shows nothing: the background load must not open RPCS3's blocking box.
	struct uwp_silent_loading_dialog final : shader_loading_dialog
	{
		void create(const std::string&, const std::string&) override {}
		void update_msg(u32, std::string) override {}
		void inc_value(u32, u32) override {}
		void set_value(u32, u32) override {}
		void set_limit(u32, u32) override {}
		void refresh() override {}
		void close() override {}
		void enable_hold_to_skip() override {}
	};
}
#endif

namespace rsx
{
	template <typename pipeline_storage_type, typename backend_storage>
	class shaders_cache
	{
		using unpacked_type = lf_fifo<std::tuple<pipeline_storage_type, RSXVertexProgram, RSXFragmentProgram>,
#ifdef ANDROID
		200
#else
		1000 // TODO: Determine best size
#endif
		>;

		struct pipeline_data
		{
			u64 vertex_program_hash;
			u64 fragment_program_hash;
			u64 pipeline_storage_hash;

			u32 vp_ctrl0;
			u32 vp_ctrl1;
			u32 vp_texture_dimensions;
			u32 vp_reserved_0;
			u64 vp_instruction_mask[9];

			u32 vp_base_address;
			u32 vp_entry;
			u16 vp_jump_table[32];

			u16 vp_multisampled_textures;
			u16 vp_reserved_1;
			u32 vp_reserved_2;

			u32 fp_ctrl;
			u32 fp_texture_dimensions;
			u32 fp_texcoord_control;
			u16 fp_height;
			u16 fp_pixel_layout;
			u16 fp_lighting_flags;
			u16 fp_shadow_textures;
			u16 fp_redirected_textures;
			u16 fp_multisampled_textures;
			u8  fp_mrt_count;
			u8  fp_reserved0;
			u16 fp_reserved1;
			u32 fp_reserved2;

			pipeline_storage_type pipeline_properties;
		};

		std::string version_prefix;
		std::string root_path;
		std::string pipeline_class_name;
		lf_fifo<std::unique_ptr<u8[]>, 100> fragment_program_data;

		backend_storage& m_storage;

#ifdef RPCS3_UWP
		std::unique_ptr<named_thread<std::function<void()>>> m_uwp_bg;
		atomic_t<bool> m_uwp_bg_abort{false};
		bool m_uwp_bg_low_prio = false;
		u64 m_uwp_build_first_until = 0; // load(): a marked game stops waiting for its saved pipelines at this time
#endif

		bool uwp_aborted() const
		{
#ifdef RPCS3_UWP
			return m_uwp_bg_abort.load() || (m_uwp_build_first_until && get_system_time() >= m_uwp_build_first_until);
#else
			return false;
#endif
		}

		static std::string get_message(u32 index, u32 processed, u32 entry_count)
		{
			return fmt::format("%s pipeline object %u of %u", index == 0 ? "Loading" : "Compiling", processed, entry_count);
		}

		void load_shaders(uint nb_workers, unpacked_type& unpacked, std::string& directory_path, std::vector<fs::dir_entry>& entries, u32 entry_count,
		    shader_loading_dialog* dlg)
		{
			atomic_t<u32> processed(0);

			std::function<void(u32)> shader_load_worker = [&](u32 stop_at)
			{
#ifdef RPCS3_UWP
				// Background build (load() below): below the game's threads, so the first minutes stay playable
				if (m_uwp_bg_low_prio)
					thread_ctrl::set_native_priority(-1);
#endif
				u32 pos;
				// Processed is incremented before work starts in order to avoid two workers working on the same shader
				while (((pos = processed++) < stop_at) && !Emu.IsStopped() && !uwp_aborted())
				{
					fs::dir_entry tmp = entries[pos];

					const auto filename = directory_path + "/" + tmp.name;
					fs::file f(filename);

					if (!f)
					{
						// Unexpected error, but avoid crash
						continue;
					}

					if (f.size() != sizeof(pipeline_data))
					{
						rsx_log.error("Removing cached pipeline object %s since it's not binary compatible with the current shader cache", tmp.name.c_str());
						fs::remove_file(filename);
						continue;
					}

					pipeline_data pdata{};
					f.read(&pdata, f.size());

					auto entry = unpack(pdata);

					if (std::get<1>(entry).data.empty() || !std::get<2>(entry).ucode_length)
					{
						continue;
					}

					m_storage.preload_programs(nullptr, std::get<1>(entry), std::get<2>(entry));

					unpacked[unpacked.push_begin()] = std::move(entry);
				}
				// Do not account for an extra shader that was never processed
				processed--;
			};

			await_workers(nb_workers, 0, shader_load_worker, processed, entry_count, dlg);
		}

		template <typename... Args>
		void compile_shaders(uint nb_workers, unpacked_type& unpacked, u32 entry_count, shader_loading_dialog* dlg, steady_clock::time_point skip_after, Args&&... args)
		{
			atomic_t<u32> processed(0);

			std::function<void(u32)> shader_comp_worker = [&](u32 stop_at)
			{
#ifdef RPCS3_UWP
				// Background build (load() below): below the game's threads, so the first minutes stay playable
				if (m_uwp_bg_low_prio)
					thread_ctrl::set_native_priority(-1);
#endif
				u32 pos;
#ifdef RPCS3_UWP
				// Background build: each pipeline waits for its turn (fewer while the game is played, none while it needs one itself)
				if (m_uwp_bg_low_prio)
				{
					while (processed < stop_at && !Emu.IsStopped() && !uwp_aborted() && thread_ctrl::state() != thread_state::aborting)
					{
						if (!uwp_shader_bg_try_enter())
						{
							thread_ctrl::wait_for(20'000);
							continue;
						}

						if ((pos = processed++) < stop_at)
						{
							auto& entry = unpacked[pos];
							m_storage.add_pipeline_entry(std::get<1>(entry), std::get<2>(entry), std::get<0>(entry), std::forward<Args>(args)...);
						}
						else
						{
							processed--; // another worker took the last one
						}

						uwp_shader_bg_leave();
					}
					return;
				}
#endif
				// Processed is incremented before work starts in order to avoid two workers working on the same shader
				while (((pos = processed++) < stop_at) && !Emu.IsStopped() && !dlg->skip_requested() && !uwp_aborted())
				{
					auto& entry = unpacked[pos];
					m_storage.add_pipeline_entry(std::get<1>(entry), std::get<2>(entry), std::get<0>(entry), std::forward<Args>(args)...);
				}
				// Do not account for an extra shader that was never processed
				processed--;
			};

			await_workers(nb_workers, 1, shader_comp_worker, processed, entry_count, dlg, skip_after);
		}

		void await_workers(uint nb_workers, u8 step, std::function<void(u32)>& worker, atomic_t<u32>& processed, u32 entry_count, shader_loading_dialog* dlg,
			steady_clock::time_point skip_after = steady_clock::time_point::max())
		{
			bool skip_enabled = false;
			const auto update_skip = [&](steady_clock::time_point now)
			{
				if (!skip_enabled && now >= skip_after)
				{
					dlg->enable_hold_to_skip();
					skip_enabled = true;
				}
			};

			if (nb_workers == 1)
			{
				steady_clock::time_point last_update;

				// Call the worker function directly, stopping it prematurely to be able update the screen
				u32 stop_at = 0;
				do
				{
					stop_at = std::min(stop_at + 10, entry_count);

					worker(stop_at);

					// Only update the screen at about 60fps since updating it everytime slows down the process
					steady_clock::time_point now = steady_clock::now();
					if ((std::chrono::duration_cast<std::chrono::milliseconds>(now - last_update) > 16ms) || (stop_at == entry_count))
					{
						dlg->update_msg(step, get_message(step, stop_at, entry_count));
						dlg->set_value(step, stop_at);
						last_update = now;
					}

					update_skip(now);
				} while (stop_at < entry_count && !Emu.IsStopped() && !dlg->skip_requested() && !uwp_aborted());
			}
			else
			{
				named_thread_group workers("RSX Worker ", nb_workers, [&]()
				{
					worker(entry_count);
				});

				u32 current_progress = 0;
				u32 last_update_progress = 0;
				while ((current_progress < entry_count) && !Emu.IsStopped() && !dlg->skip_requested() && !uwp_aborted())
				{
					thread_ctrl::wait_for(16'000); // Around 60fps should be good enough

					if (Emu.IsStopped() || uwp_aborted()) break;

					update_skip(steady_clock::now());

					current_progress = std::min(processed.load(), entry_count);

					if (last_update_progress != current_progress)
					{
						last_update_progress = current_progress;
						dlg->update_msg(step, get_message(step, current_progress, entry_count));
						dlg->set_value(step, current_progress);
					}
				}
			}

			if (!Emu.IsStopped() && !dlg->skip_requested() && !uwp_aborted())
			{
				ensure(processed == entry_count);
			}
		}

	public:

		shaders_cache(backend_storage& storage, std::string pipeline_class, std::string version_prefix_str = "v1")
			: version_prefix(std::move(version_prefix_str))
			, pipeline_class_name(std::move(pipeline_class))
			, m_storage(storage)
		{
			if (!g_cfg.video.disable_on_disk_shader_cache)
			{
				if (std::string cache_path = rpcs3::cache::get_ppu_cache(); !cache_path.empty())
				{
					root_path = std::move(cache_path) + "shaders_cache/";
				}
			}
		}

#ifdef RPCS3_UWP
		~shaders_cache()
		{
			uwp_stop_background();
		}

		// Ends the background pipeline build (load) and waits for its workers: call before the pipelines,
		// the pipe compiler or the device go away.
		void uwp_stop_background()
		{
			m_uwp_bg_abort = true;
			m_uwp_bg.reset();
		}
#endif

		template <typename... Args>
		void load(shader_loading_dialog* dlg, Args&& ...args)
		{
			if (root_path.empty())
			{
				return;
			}

#ifdef RPCS3_UWP
			uwp_shader_share::on_cache_load(root_path, pipeline_class_name, version_prefix);
#endif
			std::string directory_path = root_path + "/pipelines/" + pipeline_class_name + "/" + version_prefix;

			fs::dir root = fs::dir(directory_path);

			if (!root)
			{
				fs::create_path(directory_path);
				fs::create_path(root_path + "/raw");
				return;
			}

			std::vector<fs::dir_entry> entries;

			for (auto&& tmp : root)
			{
				if (tmp.is_directory)
					continue;

				entries.push_back(tmp);
			}

			u32 entry_count = ::size32(entries);

			if (!entry_count)
				return;

			root.rewind();

#ifdef RPCS3_UWP
			// RPCS3 for Game Vault: the game starts now and the saved pipelines are built behind it by a few workers.
			// A draw that needs one before it is built compiles it the usual async way (Async Recompiler), so at worst
			// an object shows up a moment late in the first seconds. Before: the boot waited for all of them on the
			// "Compiling pipeline object" screen (Twisted Metal: 78 s for 4,527, at every start).
			if constexpr (sizeof...(Args) == 0)
			{
				// Games that lost much play time to building pipelines (VKPipelineCompiler.cpp, uwp_mark_build_first) build
				// them now, newest first, for 2 minutes at most
				// (not needed with the interpreter: nothing is left out meanwhile)
				if (g_uwp_shader_bg_load && g_cfg.video.shadermode != shader_mode::async_with_interpreter && fs::is_file(root_path + "build_first"))
				{
					std::stable_sort(entries.begin(), entries.end(), [](const fs::dir_entry& a, const fs::dir_entry& b) { return a.mtime > b.mtime; });
					if (const u32 room = g_uwp_pipeline_limit - g_uwp_pipeline_limit / 8; g_uwp_pipeline_limit && entry_count > room)
					{
						entries.resize(room);
						entry_count = room;
					}
					rsx_log.notice("UWP: building %u saved pipelines before the game starts (it lost much play time to them before)", entry_count);
					m_uwp_build_first_until = get_system_time() + 120'000'000;
				}
				else if (g_uwp_shader_bg_load)
				{
					const u32 workers = std::clamp<u32>(g_uwp_shader_bg_workers, 1, 8);
					if (g_uwp_shader_bg_cap)
					{
						// More than the limit would be evicted again (VKPresent.cpp). Newest files first: what was played
						// or shared last. 1/8 stays free for pipelines the game asks for itself.
						std::stable_sort(entries.begin(), entries.end(), [](const fs::dir_entry& a, const fs::dir_entry& b) { return a.mtime > b.mtime; });
						if (const u32 room = g_uwp_pipeline_limit - g_uwp_pipeline_limit / 8; g_uwp_pipeline_limit && entry_count > room)
						{
							rsx_log.notice("UWP: %u saved pipelines, the limit is %u: building the newest %u, the rest when the game needs them", entry_count, g_uwp_pipeline_limit, room);
							entries.resize(room);
							entry_count = room;
						}
					}
					rsx_log.notice("UWP: building %u saved pipelines in the background (%u workers); the game starts now", entry_count, workers);
					m_uwp_bg_abort = false;
					m_uwp_bg = std::make_unique<named_thread<std::function<void()>>>("Shader Preload", std::function<void()>(
						[this, workers, entry_count, directory_path = std::move(directory_path), entries = std::move(entries)]() mutable
					{
						m_uwp_bg_low_prio = true;
						const u64 start = get_system_time();
						auto unpacked = std::make_unique<unpacked_type>();
						uwp_silent_loading_dialog quiet;
						load_shaders(workers, *unpacked, directory_path, entries, entry_count, &quiet);
						const u64 loaded = get_system_time();
						const u32 count = unpacked->size();
						compile_shaders(workers, *unpacked, count, &quiet, steady_clock::time_point::max());
						rsx_log.notice("UWP: background pipeline build %s: %u pipelines, %.1f s reading shaders + %.1f s building",
							uwp_aborted() || Emu.IsStopped() ? "stopped" : "done", count, (loaded - start) / 1e6, (get_system_time() - loaded) / 1e6);
					}));
					return;
				}
			}
#endif

			// Progress dialog
			std::unique_ptr<shader_loading_dialog> fallback_dlg;
			if (!dlg)
			{
				fallback_dlg = std::make_unique<shader_loading_dialog>();
				dlg = fallback_dlg.get();
			}

			dlg->create("Preloading cached shaders from disk.\nPlease wait...", "Shader Compilation");
			dlg->set_limit(0, entry_count);
			dlg->set_limit(1, entry_count);
			dlg->update_msg(0, get_message(0, 0, entry_count));
			dlg->update_msg(1, get_message(1, 0, entry_count));

			// The interpreter covers any pipelines we did not link, so the user may skip the linking step after a while
			const auto skip_after = g_cfg.video.shadermode == shader_mode::async_with_interpreter
				? steady_clock::now() + 60s
				: steady_clock::time_point::max();

			// Preload everything needed to compile the shaders
			unpacked_type unpacked;
			uint nb_workers = g_cfg.video.renderer == video_renderer::vulkan ? utils::get_thread_count() : 1;

			load_shaders(nb_workers, unpacked, directory_path, entries, entry_count, dlg);

			// Account for any invalid entries
			entry_count = unpacked.size();

			compile_shaders(nb_workers, unpacked, entry_count, dlg, skip_after, std::forward<Args>(args)...);

			dlg->refresh();
			dlg->close();

#ifdef RPCS3_UWP
			if (m_uwp_build_first_until)
			{
				rsx_log.notice("UWP: saved pipelines built before the start: %s, %.0f s of the 120 s used", uwp_aborted() ? "stopped at the time limit" : "all done", 120. - (std::max<u64>(m_uwp_build_first_until, get_system_time()) - get_system_time()) / 1e6);
				m_uwp_build_first_until = 0;
			}
#endif
		}

		void store(const pipeline_storage_type &pipeline, const RSXVertexProgram &vp, const RSXFragmentProgram &fp)
		{
			if (root_path.empty())
			{
				return;
			}

			if (vp.jump_table.size() > 32)
			{
				rsx_log.error("shaders_cache: vertex program has more than 32 jump addresses. Entry not saved to cache");
				return;
			}

			pipeline_data data = pack(pipeline, vp, fp);

			std::string fp_name = root_path + "/raw/" + fmt::format("%llX.fp", data.fragment_program_hash);
			std::string vp_name = root_path + "/raw/" + fmt::format("%llX.vp", data.vertex_program_hash);

			// Writeback to cache either if file does not exist or it is invalid (unexpected size)
			// Note: fs::write_file is not atomic, if the process is terminated in the middle an empty file is created
			if (fs::stat_t s{}; !fs::get_stat(fp_name, s) || s.size != fp.ucode_length)
			{
				fs::write_file(fp_name, fs::rewrite, fp.get_data(), fp.ucode_length);
			}

			if (fs::stat_t s{}; !fs::get_stat(vp_name, s) || s.size != vp.data.size() * sizeof(u32))
			{
				// (pointer and size: on a full drive the shader is not kept; the container form would end the emulator)
				fs::write_file(vp_name, fs::rewrite, vp.data.data(), vp.data.size() * sizeof(u32));
			}

			const u32 state_params[] =
			{
				data.vp_ctrl0,
				data.vp_ctrl1,
				data.fp_ctrl,
				data.vp_texture_dimensions,
				data.fp_texture_dimensions,
				data.fp_texcoord_control,
				data.fp_height,
				data.fp_pixel_layout,
				data.fp_lighting_flags,
				data.fp_shadow_textures,
				data.fp_redirected_textures,
				data.vp_multisampled_textures,
				data.fp_multisampled_textures,
				data.fp_mrt_count,
			};
			const usz state_hash = rpcs3::hash_array(state_params);

			const std::string pipeline_file_name = fmt::format("%llX+%llX+%llX+%llX.bin", data.vertex_program_hash, data.fragment_program_hash, data.pipeline_storage_hash, state_hash);
			const std::string pipeline_path = root_path + "/pipelines/" + pipeline_class_name + "/" + version_prefix + "/" + pipeline_file_name;
			fs::write_file(pipeline_path, fs::rewrite, &data, sizeof(data));
		}

		RSXVertexProgram load_vp_raw(u64 program_hash) const
		{
			RSXVertexProgram vp = {};

			fs::file f(fmt::format("%s/raw/%llX.vp", root_path, program_hash));
			if (f) f.read(vp.data, f.size() / sizeof(u32));

			return vp;
		}

		RSXFragmentProgram load_fp_raw(u64 program_hash)
		{
			fs::file f(fmt::format("%s/raw/%llX.fp", root_path, program_hash));

			RSXFragmentProgram fp = {};

			const u32 size = fp.ucode_length = f ? ::size32(f) : 0;

			if (!size)
			{
				return fp;
			}

			auto buf = std::make_unique<u8[]>(size);
			fp.data = buf.get();
			f.read(buf.get(), size);
			fragment_program_data[fragment_program_data.push_begin()] = std::move(buf);
			return fp;
		}

		std::tuple<pipeline_storage_type, RSXVertexProgram, RSXFragmentProgram> unpack(pipeline_data &data)
		{
			std::tuple<pipeline_storage_type, RSXVertexProgram, RSXFragmentProgram> result;
			auto& [pipeline, vp, fp] = result;

			vp = load_vp_raw(data.vertex_program_hash);
			fp = load_fp_raw(data.fragment_program_hash);
			pipeline = data.pipeline_properties;

			vp.ctrl = data.vp_ctrl0;
			vp.output_mask = data.vp_ctrl1;
			vp.texture_state.texture_dimensions = data.vp_texture_dimensions;
			vp.texture_state.multisampled_textures = data.vp_multisampled_textures;
			vp.base_address = data.vp_base_address;
			vp.entry = data.vp_entry;

			pack_bitset<max_vertex_program_instructions>(vp.instruction_mask, data.vp_instruction_mask);

			for (u8 index = 0; index < 32; ++index)
			{
				const auto address = data.vp_jump_table[index];
				if (address == u16{umax})
				{
					// End of list marker
					break;
				}

				vp.jump_table.emplace(address);
			}

			fp.ctrl = data.fp_ctrl;
			fp.texture_state.texture_dimensions = data.fp_texture_dimensions;
			fp.texture_state.shadow_textures = data.fp_shadow_textures;
			fp.texture_state.redirected_textures = data.fp_redirected_textures;
			fp.texture_state.multisampled_textures = data.fp_multisampled_textures;
			fp.texcoord_control_mask = data.fp_texcoord_control;
			fp.two_sided_lighting = !!(data.fp_lighting_flags & 0x1);
			fp.mrt_buffers_count = data.fp_mrt_count;

			return result;
		}

		pipeline_data pack(const pipeline_storage_type &pipeline, const RSXVertexProgram &vp, const RSXFragmentProgram &fp)
		{
			pipeline_data data_block = {};
			data_block.pipeline_properties = pipeline;
			data_block.vertex_program_hash = m_storage.get_hash(vp);
			data_block.fragment_program_hash = m_storage.get_hash(fp);
			data_block.pipeline_storage_hash = m_storage.get_hash(pipeline);

			data_block.vp_ctrl0 = vp.ctrl;
			data_block.vp_ctrl1 = vp.output_mask;
			data_block.vp_texture_dimensions = vp.texture_state.texture_dimensions;
			data_block.vp_multisampled_textures = vp.texture_state.multisampled_textures;
			data_block.vp_base_address = vp.base_address;
			data_block.vp_entry = vp.entry;

			unpack_bitset<max_vertex_program_instructions>(vp.instruction_mask, data_block.vp_instruction_mask);

			u8 index = 0;
			while (index < 32)
			{
				if (!index && !vp.jump_table.empty())
				{
					for (auto& address : vp.jump_table)
					{
						::at32(data_block.vp_jump_table, index++) = static_cast<u16>(address);
					}
				}
				else
				{
					// End of list marker
					data_block.vp_jump_table[index] = u16{umax};
					break;
				}
			}

			data_block.fp_ctrl = fp.ctrl;
			data_block.fp_texture_dimensions = fp.texture_state.texture_dimensions;
			data_block.fp_texcoord_control = fp.texcoord_control_mask;
			data_block.fp_lighting_flags = u16(fp.two_sided_lighting);
			data_block.fp_shadow_textures = fp.texture_state.shadow_textures;
			data_block.fp_redirected_textures = fp.texture_state.redirected_textures;
			data_block.fp_multisampled_textures = fp.texture_state.multisampled_textures;
			data_block.fp_mrt_count = fp.mrt_buffers_count;

			return data_block;
		}
	};

	namespace vertex_cache
	{
		// A null vertex cache
		template <typename storage_type>
		class default_vertex_cache
		{
		public:
			virtual ~default_vertex_cache() = default;
			virtual const storage_type* find_vertex_range(u32 /*local_addr*/, u32 /*data_length*/) { return nullptr; }
			virtual void store_range(u32 /*local_addr*/, u32 /*data_length*/, u32 /*offset_in_heap*/) {}
			virtual void purge() {}
		};

		struct uploaded_range
		{
			uptr local_address;
			u32 offset_in_heap;
			u32 data_length;
			u64 fingerprint;
		};

		// A weak vertex cache with no data checks or memory range locks
		// Of limited use since contents are only guaranteed to be valid once per frame
		// Supports upto 1GiB block lengths if typed and full 4GiB otherwise.
		// Using a 1:1 hash-value with robin-hood is 2x faster than what we had before with std-map-of-arrays.
		class weak_vertex_cache : public default_vertex_cache<uploaded_range>
		{
			using storage_type = uploaded_range;

		private:
			rsx::unordered_map<uptr, storage_type> vertex_ranges;

			FORCE_INLINE u64 hash(u32 local_addr, u32 data_length) const
			{
				return u64(local_addr) | (u64(data_length) << 32);
			}

		public:

			const storage_type* find_vertex_range(u32 local_addr, u32 data_length) override
			{
				const auto key = hash(local_addr, data_length);
				const auto found = vertex_ranges.find(key);

				if (found == vertex_ranges.end())
				{
					return nullptr;
				}

				// Check if data in local_address changed vs what was stored in the vertex_cache
				if (auto sudo_ptr = vm::get_super_ptr<char>(local_addr);
					data_length >= 8 && found->second.fingerprint != *utils::bless<u64>(sudo_ptr))
				{
					vertex_ranges.erase(key);
					return nullptr;
				}

				return std::addressof(found->second);
			}

			void store_range(u32 local_addr, u32 data_length, u32 offset_in_heap) override
			{
				storage_type v = {};
				v.data_length = data_length;
				v.local_address = local_addr;
				v.offset_in_heap = offset_in_heap;

				if (auto sudo_ptr = vm::get_super_ptr<char>(local_addr); data_length >= 8)
				{
					v.fingerprint = *utils::bless<u64>(sudo_ptr);
				}

				const auto key = hash(local_addr, data_length);
				vertex_ranges[key] = v;
			}

			void purge() override
			{
				vertex_ranges.clear();
			}
		};
	}
}
