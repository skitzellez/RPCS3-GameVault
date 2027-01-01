// RPCS3 UWP shell for Xbox Series X|S Dev Mode.
//
// On launch it sets up RPCS3's folders in the app's LocalState and shows the controller
// menu (uwp_frontend.cpp): game list, firmware installer, settings. An empty
// LocalState/autoboot file skips the menu and boots the first program in LocalState/boot/
// (or the bundled test ELF) like the earlier test builds, or the XMB if it contains "xmb".
// RPCS3.log goes to LocalState/rpcs3.
// While a game boots or runs the screen shows its frames, or a status color when there are
// none: blue = booting/running, green = exited cleanly, red = boot failed or fatal error.

#include "stdafx.h"
#include <set>
#include <algorithm>
#include <winsock2.h>
#include "winrt_min.h"
#include "uwp_frontend.h"
#include "uwp_localized.h"
#include "uwp_telemetry.h"
#include "uwp_update.h"
#include "uwp_xaml.h"

#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/system_utils.hpp"
#include "Emu/vfs_config.h"
#include "Emu/system_progress.hpp"
#include "Emu/VFS.h"
#include "Emu/Cell/PPUAnalyser.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Memory/vm_reservation.h"
#include "Emu/Cell/lv2/sys_sync.h"
#include "Emu/emu_callbacks.h"
#include "Emu/IdManager.h"
#include "Emu/RSX/Core/RSXRendererFactory.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/VK/VKGSRender.h"
#include "Emu/Cell/Modules/cellMsgDialog.h"
#include "Emu/Cell/Modules/cellOskDialog.h"
#include "Emu/Cell/Modules/cellSaveData.h"
#include "Emu/Cell/Modules/cellSysutil.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlay_save_dialog.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "Emu/Io/Null/null_camera_handler.h"
#include "Emu/Io/Null/null_music_handler.h"
#include "Emu/Io/Null/NullKeyboardHandler.h"
#include "Emu/Io/Null/NullMouseHandler.h"
#include "Emu/Io/KeyboardHandler.h"
#include "Emu/Io/MouseHandler.h"
#include "Emu/Audio/AudioBackend.h"
#include "Emu/Audio/Null/NullAudioBackend.h"
#include "Emu/Audio/Null/null_enumerator.h"
#include "Emu/Audio/XAudio2/XAudio2Backend.h"
#include "uwp_input.h"
#include "Input/pad_thread.h"
#include "Utilities/File.h"
#include "Utilities/Thread.h"
#include "util/logs.hpp"
#include "util/sysinfo.hpp"
#include "util/asm.hpp"
#include "util/video_source.h"
#include "Utilities/date_time.h"
#include "Emu/RSX/Overlays/overlay_message.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include <stb_image_write.h>

#include <chrono>
#include <random>
#include <cstdio>
#include <deque>
#include <functional>
#include <atomic>
#include <map>
#include <tuple>
#include <mutex>
#include <thread>
#include <vector>
#include <unordered_map>
// Game Vault: fsr=1 in the start link (uwp_xaml.cpp reads it, uwp_main.cpp applies it)
extern atomic_t<u64> g_uwp_iso_missing; // ISO.cpp: bytes missing at the end of the loaded disc image
extern std::atomic<bool> g_gv_link_fsr;
extern std::atomic<int> g_gv_link_fsr_pct;   // fsrs=<percent>: Game Vault's FSR strength

#include <d3d11_1.h>
#include <dxgi1_2.h>

LOG_CHANNEL(vk_drv_log, "DZN");
extern "C" void uwp_heap_guard_open_log(const wchar_t* path);
extern "C" void uwp_lazy_report(char* out, size_t size);
extern "C" void (*uwp_vkshim_log)(const char* where, const char* text);
LOG_CHANNEL(sys_log, "SYS");
LOG_CHANNEL(cellSaveData);

// RPCS3 for Game Vault: the save data list on RPCS3's own on-screen dialog (rpcs3qt/save_data_dialog.cpp without
// its Qt fallback). -2 = cancelled, -1 = new save, otherwise the save picked.
class uwp_save_dialog final : public SaveDialogBase
{
public:
	s32 ShowSaveDataList(const std::string& base_dir, std::vector<SaveDataEntry>& save_entries, s32 focused, u32 op, vm::ptr<CellSaveDataListSet> listSet, bool enable_overlay) override
	{
		cellSaveData.notice("UWP: save list (%d saves, focused %d, op 0x%x)", save_entries.size(), focused, op);
		const bool use_end = sysutil_send_system_cmd(CELL_SYSUTIL_DRAWING_BEGIN, 0) >= 0;
		s32 result = -2;
		if (auto manager = g_fxo->try_get<rsx::overlays::display_manager>())
		{
			const s32 picked = manager->create<rsx::overlays::save_dialog>()->show(base_dir, save_entries, focused, op, listSet, enable_overlay);
			if (picked != rsx::overlays::user_interface::selection_code::error)
				result = picked;
			else
				cellSaveData.error("UWP: save list dialog returned an error");
		}
		else
		{
			cellSaveData.error("UWP: no on-screen dialogs, save list cancelled");
		}
		cellSaveData.notice("UWP: save list answered %d", result);
		if (use_end)
			sysutil_send_system_cmd(CELL_SYSUTIL_DRAWING_END, 0);
		return result;
	}
};

extern std::string g_android_executable_dir;
extern std::string g_android_config_dir;
extern std::string g_android_cache_dir;
extern void ppu_precompile(std::vector<std::string>& dir_queue, std::vector<ppu_module<lv2_obj>*>* loaded_modules, bool is_fast_compilation);
extern thread_local bool g_ppu_precompile_prx_only;

extern bool (*g_uwp_gpu_lost)(); // descriptors.cpp
extern u32 g_uwp_desc_pool_max; // VKProgramPipeline.cpp
extern bool g_uwp_deferred_shader_compile; // VKProgramPipeline.cpp
extern u32 g_uwp_pipeline_limit; // VKPresent.cpp
extern bool g_uwp_static_pipeline_state; // VKPipelineCompiler.cpp
extern std::string g_uwp_rsx_flag_dir; // VKPipelineCompiler.cpp
namespace vk { void uwp_quick_save_pipeline_cache(unsigned int max_wait_ms); } // VKPipelineCompiler.cpp
extern bool g_uwp_pso_library; // VKPipelineCompiler.cpp
extern bool g_uwp_pso_times; std::string uwp_d3d12_pso_lines(); // uwp_d3d12_watch.cpp, test runs
extern bool g_uwp_shader_bg_load; extern u32 g_uwp_shader_bg_workers; // VKPipelineCompiler.cpp, used in rsx_cache.h
extern bool g_uwp_shader_bg_yield, g_uwp_shader_bg_cap, g_uwp_shader_demand_first; // VKPipelineCompiler.cpp
extern u32 g_uwp_shader_bg_play_workers, g_uwp_shader_bg_play_draws; // VKPipelineCompiler.cpp
extern "C" void* uwp_lazy_lookup(const wchar_t* dll, const char* name); // uwp_lazyresolve.c
namespace rsx { extern bool g_uwp_rsx_nap_wake; }
namespace rsx { extern u32 g_uwp_rsx_idle_sleep_us; extern bool g_uwp_fifo_partial_line, g_uwp_fifo_retry_cap; } // RSXFIFO.cpp
namespace rsx { extern atomic_t<u64> g_uwp_mem_poll_at_us, g_uwp_mem_poll_max_us; } // RSXThread.cpp
namespace vk { extern bool g_uwp_cb_ring_long; } // VKGSRender.cpp
namespace vk { extern bool g_uwp_async_present_copy; } // VKCommandStream.cpp
namespace vk { extern bool g_uwp_texture_dma_upload; } // VKTexture.cpp
extern u64 g_uwp_usleep_spin_us; // lv2.cpp
extern bool g_uwp_um_wait; // lv2.cpp
extern bool g_uwp_hires_sleep; // lv2.cpp
extern u64 g_uwp_user_cmd_wait_ms; // sys_rsx.cpp
extern bool g_uwp_user_cmd_shared; // sys_rsx.cpp
extern bool g_uwp_user_cmd_test; // sys_event.cpp
namespace vk { extern bool g_uwp_gfx_msaa_allowed; extern bool g_uwp_rt_readahead; } // vkutils/device.cpp, VKGSRender.cpp
extern atomic_t<u64> g_uwp_usleep_spun_us, g_uwp_usleep_timer_us; // lv2.cpp
extern u64 g_uwp_hires_slack_us, g_uwp_usleep_host_under, g_uwp_usleep_yield_under; // lv2.cpp
extern u64 g_uwp_spu_penalty_us; // SPUThread.cpp
void uwp_spu_sample_tick(bool report); // SPUThread.cpp
extern bool g_uwp_handoff; // lv2.cpp
extern u32 g_uwp_spin_yield; // vm.cpp
extern bool g_uwp_gpu_prof; // VKRenderPass.cpp
namespace vk { extern bool g_uwp_flush_spin, g_uwp_tight_copies, g_uwp_tex_pad; extern u32 g_uwp_tex_gpu_deswizzle_min; } // VKGSRender.cpp
namespace rsx { extern bool g_uwp_idle_reports, g_uwp_fifo_get_ahead; } // RSXFIFO.cpp
namespace rsx { extern bool g_uwp_fifo_plain; }
extern atomic_t<u64> g_uwp_spin_yields, g_uwp_spin_sleeps;
void uwp_handoff_report(f64 secs); // lv2.cpp
void uwp_chain_tick(); void uwp_log_cpu_topology(); void uwp_tm_dump_tick(); extern bool g_uwp_dma_rsx_lock_all; // SPUThread.cpp
extern "C" int uwp_vkrec_submits(int* state, uint64_t* age_us, uint64_t* took_us, int count);
extern atomic_t<bool> g_uwp_tex_keep; // VKTextureCache.cpp
extern bool g_uwp_mirror_writes; // VKGSRender.cpp
extern "C" volatile int uwp_vkrec_want, uwp_vkrec_stress, uwp_vkrec_sync; // uwp/vkshim/vkrec.cpp
void uwp_cpu_place_tick(u32 mode); void uwp_host_prof_tick(bool on); void uwp_host_prof_report(); // uwp_chain.cpp
extern std::string g_uwp_chain_dir; // uwp_chain.cpp
static bool g_uwp_tm_dump = false; // LocalState/tm_dump
extern "C" void (*uwp_pgo_dump_fn)(const char* path);
void (*uwp_pgo_dump_fn)(const char* path) = nullptr; // set in training builds (uwp/pgo)
bool uwp_game_is_played(); // VKPipelineCompiler.cpp
static bool g_uwp_mem_breakdown_always = false;
extern bool g_uwp_spu_penalty_block, g_uwp_spu_penalty_repeat_only, g_uwp_spu_sites, g_uwp_spu_branch_cache; // SPUThread.cpp
static bool g_uwp_spu_sample = false;
// 12-15 Series X A/B, Twisted Metal menu: RPCS3 ms sleeps 8.2 fps, 0 us 10.3, 300 us 10.7, 1000 us 10.8 (all ~11 once
// the background pipeline build ends); Ace Combat AH stays at its 30 cap. 300 keeps a short wait for games the limit helps.
static constexpr u64 g_uwp_spu_penalty_default_us = 300;
extern bool g_uwp_host_wait_plain, g_uwp_usleep_auto; // lv2.cpp

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// Sleep about `us` microseconds on this thread's high-resolution timer; false if there is none.
bool uwp_hires_sleep(u64 us)
{
	thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

	if (!timer)
	{
		return false;
	}

	LARGE_INTEGER due{};
	due.QuadPart = -static_cast<s64>(us * 10); // relative, 100 ns units

	if (!SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
	{
		return false;
	}

	return WaitForSingleObjectEx(timer, INFINITE, FALSE) == WAIT_OBJECT_0;
}

extern bool g_uwp_spu_own_line; // SPUThread.cpp
extern u32 g_uwp_spu_llvm_workers; // SPUCommonRecompiler.cpp
extern std::string uwp_describe_jump_puts(u32 count); // SPUThread.cpp
extern u32 g_uwp_spu_boot_seconds; // SPUCommonRecompiler.cpp
extern std::string g_uwp_config_override_path; // System.cpp
namespace pad { extern void (*g_uwp_open_pause_menu)(); } // pad_thread.cpp
extern "C" HANDLE WINAPI CreateFileFromAppW(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

namespace
{
	enum class shell_state : u32
	{
		booting,
		running,
		finished,
		failed,
	};

	atomic_t<shell_state> g_state{shell_state::booting};

	// Output size of the emulated display; matches the CoreWindow swapchain.
	constexpr u32 c_display_width = 1920;
	constexpr u32 c_display_height = 1080;

	// Latest frame from the Vulkan renderer, picked up by the UI thread.
	std::mutex g_frame_mutex;
	// First fatal log line since the last boot, shown on the error screen (guarded by g_frame_mutex).
	std::string g_fatal_text;
	void start_background_precompile(u32 ticks);
	void report_stall(u32 ticks);
	bool start_autotest();
	void run_autotest();
	// Triple buffer: the emulator fills g_frame_spare without the lock and swaps it into
	// g_frame_pixels; the render loop swaps that out into its own buffer, so neither side
	// holds the lock during an 8 MB copy.
	std::vector<u8> g_frame_pixels, g_frame_spare;
	std::mutex g_frame_spare_mutex; // only the emulator side; guards g_frame_spare
	u32 g_frame_width = 0, g_frame_height = 0;
	u64 g_frame_serial = 0;

	void save_screenshot(std::vector<u8> data, u32 width, u32 height, bool is_bgra);

	// Stand-in for the desktop game window: fixed size, no native handle. The Vulkan
	// renderer presents through swapchain_UWP, which calls uwp_present_frame().
	class uwp_gs_frame final : public GSFrameBase
	{
	public:
		void close() override {}
		void reset() override {}
		bool shown() override { return true; }
		void hide() override {}
		void show() override {}
		void toggle_fullscreen() override {}
		// No native window, so it fits any backend: report the current one so it is always reused.
		video_renderer renderer() const override { return rsx::resolve_render_backend_type(g_cfg.video.renderer); }

		void delete_context(draw_context_t) override {}
		draw_context_t make_context() override { return nullptr; }
		void set_current(draw_context_t) override {}
		void flip(draw_context_t, bool) override {}
		int client_width() override { return c_display_width; }
		int client_height() override { return c_display_height; }
		f64 client_display_rate() override { return 60.0; }
		bool has_alpha() override { return false; }

		display_handle_t handle() const override { return nullptr; }

		bool can_consume_frame() const override { return false; }
		void present_frame(std::vector<u8>&&, u32, u32, u32, bool) const override {}
		void take_screenshot(std::vector<u8>&& data, u32 width, u32 height, bool is_bgra) override
		{
			std::thread([data = std::move(data), width, height, is_bgra]() mutable { save_screenshot(std::move(data), width, height, is_bgra); }).detach();
		}

		void update_title(double) override {}
	};

	// The emulator thread plays the role of desktop RPCS3's Qt main thread: requests from
	// other threads are queued and run by its loop, never on the requesting thread (the
	// emulation join thread would otherwise wait on itself during shutdown).
	DWORD g_main_thread_id = 0;
	std::mutex g_main_queue_mutex;
	std::deque<std::pair<std::function<void()>, atomic_t<u32>*>> g_main_queue;

	void run_main_thread_queue()
	{
		while (true)
		{
			std::pair<std::function<void()>, atomic_t<u32>*> item;
			{
				std::lock_guard lock(g_main_queue_mutex);
				if (g_main_queue.empty())
					return;
				item = std::move(g_main_queue.front());
				g_main_queue.pop_front();
			}

			item.first();
			if (item.second)
			{
				*item.second = true;
				item.second->notify_one();
			}
		}
	}
	std::string g_local_dir; // LocalState, with trailing slash

	std::string g_storage_root; // folder on the big drive chosen by choose_cache_dir ("E:/RPCS3/"), empty = LocalState

	// The pause menu's Screenshot: a PNG next to the caches on the big drive (E:/RPCS3/screenshots/<title id>/),
	// where a PC can read it, or in LocalState without one. Called on a thread of its own.
	void save_screenshot(std::vector<u8> data, u32 width, u32 height, bool is_bgra)
	{
		if (data.size() < usz{width} * height * 4)
			return;
		u32* px = reinterpret_cast<u32*>(data.data());
		for (usz i = 0, n = usz{width} * height; i < n; i++)
			px[i] = (is_bgra ? ((px[i] & 0xFF) << 16) | (px[i] & 0xFF00) | ((px[i] >> 16) & 0xFF) : px[i]) | 0xFF000000;

		const std::string id = Emu.GetTitleID();
		const std::string dir = (g_storage_root.empty() ? g_local_dir : g_storage_root) + "screenshots/" + (id.empty() ? std::string() : id + "/");
		const std::string path = dir + (id.empty() ? "" : id + "_") + date_time::current_time_narrow<'_'>() + ".png";
		std::vector<u8> png;
		const bool encoded = fs::create_path(dir) && stbi_write_png_to_func([](void* ctx, void* bytes, int size)
		{
			auto& out = *static_cast<std::vector<u8>*>(ctx);
			out.insert(out.end(), static_cast<u8*>(bytes), static_cast<u8*>(bytes) + size);
		}, &png, static_cast<int>(width), static_cast<int>(height), 4, data.data(), static_cast<int>(width * 4));
		if (!encoded || !fs::write_file(path, fs::rewrite, png))
		{
			sys_log.error("UWP: could not save the screenshot to %s (%s)", path, fs::g_tls_error);
			rsx::overlays::queue_message(std::string("Couldn't save the screenshot"));
			return;
		}
		sys_log.success("UWP: screenshot saved to %s (%ux%u, %u KB)", path, width, height, png.size() >> 10);
		rsx::overlays::queue_message(std::string("Screenshot saved to " + path));
	}

	// Names the steps of the start-up that take long (each start lost 5 s in three of them, unseen until 12-31)
	void boot_step(const char* done)
	{
		static u64 s_last = 0;
		const u64 now = GetTickCount64();
		if (s_last && now - s_last >= 100)
			sys_log.always()("UWP: start-up: %s took %u ms", done, now - s_last);
		s_last = now;
	}

	// The app's own storage on the Xbox (LocalState, drive Q:) has only a few MB free, far too
	// little for the PPU/SPU/shader caches (hundreds of MB for the XMB alone). Put the cache on
	// the drive with the most free space (USB or the dev drive) when one has at least 2 GB;
	// LocalState/storage can name a folder instead, or say "local" to keep it in LocalState.
	std::string choose_cache_dir()
	{
		const std::string local_cache = g_local_dir + "rpcs3/cache/";
		g_android_cache_dir = local_cache;
		std::string note;
		fs::device_stat st{};
		if (fs::statfs(g_local_dir, st))
			note += fmt::format("LocalState %llu MB free of %llu MB", st.avail_free >> 20, st.total_size >> 20);

		std::string choice;
		if (fs::file f{g_local_dir + "storage"})
		{
			choice = fmt::trim(f.to_string(), " \t\r\n");
			if (choice == "local")
				return note + "; cache in LocalState (LocalState/storage says local)";
			if (!choice.empty() && choice.back() != '/' && choice.back() != '\\')
				choice += '/';
		}

		if (choice.empty())
		{
			u64 best = 2ull << 30;
			for (char d = 'D'; d <= 'Z'; d++)
			{
				const std::string root = fmt::format("%c:/", d);
				if (root[0] == g_local_dir[0] || !fs::is_dir(root) || !fs::statfs(root, st))
					continue;
				note += fmt::format("; %s %llu MB free of %llu MB", root, st.avail_free >> 20, st.total_size >> 20);
				if (st.avail_free > best)
				{
					best = st.avail_free;
					choice = root + "RPCS3/";
				}
			}
		}

		if (choice.empty())
			return note + "; no drive with 2 GB free, cache in LocalState";

		const std::string dir = choice + "cache/";
		if (!fs::create_path(dir) || !fs::write_file(dir + "write_test", fs::rewrite, std::string_view("ok")))
			return note + fmt::format("; cannot write to %s (%s), cache in LocalState", dir, fs::g_tls_error);
		fs::remove_file(dir + "write_test");
		g_android_cache_dir = dir;
		g_storage_root = choice;
		rpcs3::utils::g_uwp_savestates_dir = choice + "savestates/";

		// The old cache in LocalState only takes the space the rest of the app needs.
		if (fs::is_dir(local_cache))
			fs::remove_all(local_cache, true, true);
		return note + "; cache on " + dir;
	}


	// Shown as a loading screen while place_hdd moves dev_hdd0 (the menu is not up yet).
	atomic_t<bool> g_hdd_moving{false};
	atomic_t<u64> g_hdd_moved_bytes{0};

	// Copies every file under src to the same place under dst, keeping a file already in dst
	// unless the one in src is newer. Each file is copied to a .part name and renamed when
	// complete, so a move cut off midway never leaves a half file that looks finished.
	// Returns false at the first file that cannot be copied.
	bool copy_tree(const std::string& src, const std::string& dst, u64& files, u64& bytes)
	{
		if (!fs::create_path(dst))
		{
			sys_log.error("UWP: cannot create %s (%s)", dst, fs::g_tls_error);
			return false;
		}

		for (const auto& entry : fs::dir(src))
		{
			if (entry.name == "." || entry.name == "..")
				continue;

			if (entry.is_directory)
			{
				if (!copy_tree(src + entry.name + "/", dst + entry.name + "/", files, bytes))
					return false;
				continue;
			}

			fs::stat_t have{};
			const bool there = fs::get_stat(dst + entry.name, have) && !have.is_directory;
			if (there && have.mtime >= entry.mtime)
				continue;

			const std::string part = dst + entry.name + ".rpcs3part";
			if (!fs::copy_file(src + entry.name, part, true) || !fs::rename(part, dst + entry.name, true))
			{
				fs::remove_file(part);
				// a file the drive already has, that an older install of the app wrote and this one may not replace
				// (owner console 11-23: home/00000001/localusername): the drive's copy stays, the move goes on
				if (there)
				{
					sys_log.warning("UWP: kept the drive's %s%s (could not replace it: %s)", dst, entry.name, fs::g_tls_error);
					continue;
				}
				sys_log.error("UWP: cannot copy %s%s to %s (%s)", src, entry.name, dst, fs::g_tls_error);
				return false;
			}

			files++;
			if ((bytes >> 30) != ((bytes + entry.size) >> 30))
				sys_log.always()("UWP: moving dev_hdd0: %llu MB so far", (bytes + entry.size) >> 20);
			bytes += entry.size;
			g_hdd_moved_bytes += entry.size;
		}

		return true;
	}

	// The PS3 hard drive (dev_hdd0: installed games, game data, saves, licenses) used to live in
	// LocalState like the rest of the config. LocalState shares a nearly full volume on the Xbox
	// (2 MB free in the user's log), so games died with "Not enough space on the device" as soon
	// as they wrote game data. dev_hdd0 now lives on the big drive next to the cache (moved there
	// once from LocalState, newer files win) and LocalState/hdd_home remembers where. Without that
	// drive games and package installs are refused (g_no_storage) rather than run from LocalState;
	// LocalState/storage "local" allows LocalState on purpose. dev_hdd1 (a scratch cache) follows
	// the cache drive. The mounts are written to vfs.yml, which Emu.Init reads on every boot.
	std::string g_no_storage;
	std::string place_hdd()
	{
		const std::string local_hdd0 = g_android_config_dir + "dev_hdd0/";
		const std::string local_hdd1 = g_android_config_dir + "dev_hdd1/";
		const std::string home_file = g_local_dir + "hdd_home";
		bool local_wanted = false; // LocalState/storage says "local"
		if (fs::file f{g_local_dir + "storage"})
			local_wanted = fmt::trim(f.to_string(), " \t\r\n") == "local";

		std::string home;
		if (fs::file f{home_file})
			home = fmt::trim(f.to_string(), " \t\r\n");
		if (home.empty() && !g_storage_root.empty())
			home = g_storage_root + "dev_hdd0/";

		std::string note;
		bool use_home = !home.empty();

		// Game Vault 12-16: drive letters swap when USB drives are plugged in another order (owner Series X: the 1 TB
		// drive was E: and became F:, a small stick that also had RPCS3/dev_hdd0 became E:). A letter alone then points
		// at the wrong drive's saves. The home folder's drive carries an id file next to dev_hdd0 (gv_home_id) that
		// LocalState/hdd_home_id remembers; the folder with the matching id is the home, whatever its letter.
		const std::string id_file = g_local_dir + "hdd_home_id";
		const auto id_path = [](const std::string& h)
		{
			const std::string tail = "dev_hdd0/";
			return (h.size() > tail.size() && h.ends_with(tail) ? h.substr(0, h.size() - tail.size()) : h) + "gv_home_id";
		};
		const auto read_id = [](const std::string& path)
		{
			fs::file f{path};
			return f ? fmt::trim(f.to_string(), " \t\r\n") : std::string();
		};
		std::string home_id = read_id(id_file);
		if (use_home && !home_id.empty() && read_id(id_path(home)) != home_id)
		{
			const std::string rest = home.substr(2);
			for (char d = 'D'; d <= 'Z'; d++)
			{
				const std::string there = std::string(1, d) + ":" + rest;
				if (d != 'Q' && there != home && fs::is_dir(there) && read_id(id_path(there)) == home_id)
				{
					note = fmt::format("dev_hdd0 was on %s; its drive is now %s (same drive id)", home, there.substr(0, 2));
					home = there;
					fs::write_file(home_file, fs::rewrite, home);
					break;
				}
			}
		}

		if (use_home && !fs::is_dir(home.substr(0, 3)))
		{
			// The USB drive came back with another letter (F: -> E:; owner console 11-23: every game blocked with
			// "Your games and saves are on F:" while they were on E:). The same folder on another drive is the same
			// drive: the home follows it.
			const std::string rest = home.substr(2);   // "/RPCS3/dev_hdd0/"
			std::string moved;
			for (char d = 'D'; d <= 'Z' && moved.empty(); d++)
			{
				const std::string there = std::string(1, d) + ":" + rest;
				if (d != 'Q' && fs::is_dir(there))
					moved = there;
			}
			if (!moved.empty())
			{
				// Game Vault 12-15: used for this start only, hdd_home is NOT rewritten. On the owner's Series X the big
				// drive E: dropped off and a small older stick (F:) also had an RPCS3/dev_hdd0 folder: the old code made F:
				// the home for good, so the real saves on E: would have stayed hidden after E: came back.
				note = fmt::format("dev_hdd0 is on %s, which is not connected; using %s for now (the same folder on another drive)", home, moved);
				home = moved;
			}
			else
			{
				note = fmt::format("dev_hdd0 is on %s, which is not connected", home);
				use_home = false;
			}
		}
		else if (!use_home)
		{
			note = "no drive with 2 GB free for dev_hdd0";
		}

		if (use_home && fs::is_dir(local_hdd0))
		{
			u64 files = 0, bytes = 0;
			sys_log.always()("UWP: moving dev_hdd0 from LocalState to %s", home);
			g_hdd_moving = true;
			const bool copied = copy_tree(local_hdd0, home, files, bytes);
			g_hdd_moving = false;
			if (copied)
			{
				fs::remove_all(local_hdd0, true, true);
				note = fmt::format("moved dev_hdd0 from LocalState to %s (%llu files, %llu MB)", home, files, bytes >> 20);
			}
			else
			{
				note = fmt::format("could not move dev_hdd0 to %s (see above)", home);
				use_home = false;
			}
		}

		if (use_home && !fs::is_file(home_file))
			fs::write_file(home_file, fs::rewrite, home);

		// Give the home's drive its id (first start with this version, or a new home)
		// (only when no id exists yet: a home without the remembered id may be another drive that took the letter)
		// 12-16: an app reinstall clears LocalState but the drive keeps its id: take that id back, never write a new one
		// over it (a new id would leave any other copy that remembered the old one pointing nowhere)
		if (use_home && home_id.empty() && fs::is_dir(home) && home == read_id(home_file))
		{
			if (std::string on_drive = read_id(id_path(home)); on_drive.size() == 32)
			{
				home_id = on_drive;
				fs::write_file(id_file, fs::rewrite, home_id);
				sys_log.always()("UWP: dev_hdd0 drive id %s kept from %s", home_id, id_path(home));
			}
		}
		if (use_home && home_id.empty() && fs::is_dir(home) && home == read_id(home_file))
		{
			std::random_device rd;
			home_id = fmt::format("%08x%08x%08x%08x", rd(), rd(), rd(), rd());
			fs::write_file(id_file, fs::rewrite, home_id);
			fs::write_file(id_path(home), fs::rewrite, home_id);
			sys_log.always()("UWP: dev_hdd0 drive id %s written to %s", home_id, id_path(home));
		}

		if (!use_home && !local_wanted)
		{
			g_no_storage = "Games need a USB drive (or external hard drive) connected to the Xbox. "
				"The app's own storage is far too small for games and saves.\n\n"
				"Connect the drive and restart the app.";
			if (!home.empty())
				g_no_storage += fmt::format(" Your games and saves are on %s.", home.substr(0, 2));
		}

		// Emu.Init refuses (fatal) a VFS path that isn't the default and doesn't exist yet.
		if (use_home)
			fs::create_path(home);
		if (!g_storage_root.empty())
			fs::create_path(g_storage_root + "dev_hdd1/");

		boot_step("looking for the hard drive folder");
		g_cfg_vfs.load();
		boot_step("reading the folder settings");
		if (use_home)
			g_cfg_vfs.dev_hdd0.from_string(home);
		else
			g_cfg_vfs.dev_hdd0.from_default();
		if (!g_storage_root.empty())
			g_cfg_vfs.dev_hdd1.from_string(g_storage_root + "dev_hdd1/");
		else
			g_cfg_vfs.dev_hdd1.from_default();
		g_cfg_vfs.save();
		boot_step("writing the folder settings");

		if (!g_storage_root.empty() && fs::is_dir(local_hdd1))
			fs::remove_all(local_hdd1, true, true);

		if (!note.empty())
			note += "; ";
		note += fmt::format("dev_hdd0 on %s, dev_hdd1 on %s", g_cfg_vfs.get(g_cfg_vfs.dev_hdd0), g_cfg_vfs.get(g_cfg_vfs.dev_hdd1));
		if (!g_no_storage.empty())
			note += "; games are blocked until a drive is connected";
		return note;
	}

	std::string wide_to_utf8(const wchar_t* s)
	{
		const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
		std::string out(std::max(n, 1) - 1, '\0');
		WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
		return out;
	}

	std::string get_local_state_dir()
	{
		using namespace winrt_min;
		IApplicationDataStatics* statics = nullptr;
		IApplicationData* data = nullptr;
		IInspectable* folder = nullptr;
		IStorageItem* item = nullptr;
		HSTRING path = nullptr;
		std::string result;

		if (SUCCEEDED(get_factory(L"Windows.Storage.ApplicationData", IID_IApplicationDataStatics, &statics)) &&
			SUCCEEDED(statics->get_Current(&data)) && SUCCEEDED(data->get_LocalFolder(&folder)) &&
			SUCCEEDED(folder->QueryInterface(IID_IStorageItem, reinterpret_cast<void**>(&item))) && SUCCEEDED(item->get_Path(&path)))
		{
			result = wide_to_utf8(WindowsGetStringRawBuffer(path, nullptr));
			std::replace(result.begin(), result.end(), '\\', '/');
			result += '/';
		}

		if (path) WindowsDeleteString(path);
		if (item) item->Release();
		if (folder) folder->Release();
		if (data) data->Release();
		if (statics) statics->Release();
		return result;
	}

	std::string get_package_dir()
	{
		std::wstring buf(MAX_PATH * 4, L'\0');
		const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
		buf.resize(n);
		std::string dir = wide_to_utf8(buf.c_str());
		std::replace(dir.begin(), dir.end(), '\\', '/');
		dir.resize(dir.rfind('/') + 1);
		return dir;
	}

	extern "C" void uwp_heap_guard_summary(char* buf, std::size_t size, unsigned top);
	extern "C" void uwp_d3d12_watch_summary(char* buf, std::size_t size);
	extern "C" void uwp_d3d12_first_failure(char* buf, std::size_t size);
	extern "C" bool uwp_d3d12_device_lost();

	// What the committed memory of this process is, by kind, from a walk of the address space.
	// Guest memory is counted in the sudo view only (the base view maps the same sections).
	void log_memory_breakdown()
	{
		const u64 base = reinterpret_cast<u64>(vm::g_base_addr), sudo = reinterpret_cast<u64>(vm::g_sudo_addr);
		const u64 exec = reinterpret_cast<u64>(vm::g_exec_addr), stat = reinterpret_cast<u64>(vm::g_stat_addr);
		auto in = [](u64 a, u64 start, u64 size) { return a >= start && a < start + size; };

		u64 guest = 0, guest_base = 0, exec_table = 0, stat_area = 0, jit = 0, mapped = 0, priv = 0, image = 0, total = 0;
		u64 biggest_priv = 0, biggest_priv_addr = 0;
		std::unordered_map<u64, u64> priv_by_base; // committed private bytes per allocation

		for (u64 addr = 0x10000; addr < 0x7fff'ffff'0000;)
		{
			MEMORY_BASIC_INFORMATION mem{};
			if (!VirtualQuery(reinterpret_cast<void*>(addr), &mem, sizeof(mem)))
				break;

			const u64 start = reinterpret_cast<u64>(mem.BaseAddress), size = mem.RegionSize;
			addr = start + size;

			if (mem.State != MEM_COMMIT)
				continue;

			if (in(start, base, 0x1'0000'0000))
			{
				guest_base += size;
				continue;
			}

			total += size;

			if (in(start, sudo, 0x1'0000'0000))
				guest += size;
			else if (in(start, exec, 0x2'0000'0000))
				exec_table += size;
			else if (in(start, stat, 0x1'0000'0000))
				stat_area += size;
			else if (mem.Type == MEM_IMAGE)
				image += size;
			else if (mem.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
				jit += size;
			else if (mem.Type == MEM_MAPPED)
				mapped += size;
			else
			{
				priv += size;
				priv_by_base[reinterpret_cast<u64>(mem.AllocationBase)] += size;
				if (size > biggest_priv)
					biggest_priv = size, biggest_priv_addr = start;
			}
		}

		constexpr double mb = 1048576.0;
		sys_log.notice("UWP memory: committed %.0f MB = guest %.0f (base view %.0f) + PPU exec table %.0f + stat %.0f + JIT code %.0f + other mapped %.0f + private %.0f (largest %.0f at 0x%x) + images %.0f",
			total / mb, guest / mb, guest_base / mb, exec_table / mb, stat_area / mb, jit / mb, mapped / mb, priv / mb, biggest_priv / mb, biggest_priv_addr, image / mb);

		// Private memory by allocation size (heap segments, D3D12 heaps, big buffers), and the largest ones.
		static constexpr u64 bucket_limits[] = {0x10'0000, 0x100'0000, 0x400'0000, ~0ull};
		static constexpr const char* bucket_names[] = {"<1 MB", "1-16 MB", "16-64 MB", ">=64 MB"};
		u64 bucket_bytes[4]{}, bucket_count[4]{};
		std::vector<std::pair<u64, u64>> largest;
		for (const auto& [alloc_base, bytes] : priv_by_base)
		{
			u32 b = 0;
			while (bytes >= bucket_limits[b])
				b++;
			bucket_bytes[b] += bytes;
			bucket_count[b]++;
			largest.emplace_back(bytes, alloc_base);
		}
		std::sort(largest.begin(), largest.end(), std::greater<>());
		std::string text;
		for (u32 b = 0; b < 4; b++)
			fmt::append(text, "%s%s: %u allocs %.0f MB", b ? ", " : "", bucket_names[b], bucket_count[b], bucket_bytes[b] / mb);
		text += " | largest:";
		for (usz i = 0; i < std::min<usz>(largest.size(), 8); i++)
			fmt::append(text, " %.1f MB@0x%x", largest[i].first / mb, largest[i].second);
		sys_log.notice("UWP private memory: %s", text);

		char heap[1024];
		uwp_heap_guard_summary(heap, sizeof(heap), 12);
		sys_log.notice("UWP heap: %s", heap);

		char d3d12[1536];
		uwp_d3d12_watch_summary(d3d12, sizeof(d3d12));
		sys_log.notice("UWP D3D12: %s", d3d12);
	}

	UINT64 get_app_memory_usage(UINT64* limit = nullptr)
	{
		// The compile gate asks for every compile job; keep the factory instead of looking it up each time.
		static winrt_min::IMemoryManagerStatics* const mm = []
		{
			winrt_min::IMemoryManagerStatics* p = nullptr;
			return SUCCEEDED(winrt_min::get_factory(L"Windows.System.MemoryManager", winrt_min::IID_IMemoryManagerStatics, &p)) ? p : nullptr;
		}();
		UINT64 usage = 0;
		if (mm)
		{
			mm->get_AppMemoryUsage(&usage);
			if (limit)
				mm->get_AppMemoryUsageLimit(limit);
		}
		return usage;
	}

	void log_app_memory(std::string_view when)
	{
		UINT64 limit = 0;
		const UINT64 usage = get_app_memory_usage(&limit);
		sys_log.notice("UWP: app memory %.3f GB of %.3f GB (%s)", usage / 1073741824.0, limit / 1073741824.0, when);
		// The breakdown walks the whole address space: 87-140 ms on the Xbox, every 10-15 s, with the process's memory
		// lock taken again and again (page faults and protection changes of the game's threads wait for it). While the
		// game is played only when memory runs low. LocalState/mem_breakdown_always = every time.
		if (g_uwp_mem_breakdown_always || !uwp_game_is_played() || (limit && usage + (512ull << 20) >= limit))
			log_memory_breakdown();
		// Also in a small file of its own: the console ends an app silently when it runs out of
		// memory, and RPCS3.log may have stopped at its size cap long before that.
		if (fs::file f{g_local_dir + "memory.log", fs::write + fs::create + fs::append})
			f.write(fmt::format("%.1f s: app memory %.3f GB of %.3f GB (%s)\n", get_system_time() / 1'000'000., usage / 1073741824.0, limit / 1073741824.0, when));
	}

	// Game Vault's report log (2026-11-14): "PS3 (RPCS3).log" in the shared games\logs folder, which Game Vault sends
	// with its reports when the player said yes. RPCS3.log itself is far too big and mostly routine lines, so this one
	// keeps only what helps find a problem: warnings, errors and fatal errors (a line repeated more than 20 times is
	// counted, not written), RPCS3's "UWP:" notes, the game's name and serial, and once a minute
	// "Game Vault: frame rate <fps>, CPU <%>, memory <MB> MB, memory limit <MB> MB" - the words Game Vault's report
	// tools read for every emulator. A fatal error starts with "===== CRASH REPORT (RPCS3) =====".
	std::atomic<u64> g_gv_frames{0};   // frames shown (uwp_present_frame)

	struct gv_report_log final : logs::listener
	{
		std::mutex mutex;
		fs::file file;
		std::string path;
		usz bytes = 0;
		bool crash_marked = false;
		std::unordered_map<std::string, u32> repeats;

		static std::string publisher_logs_dir(const std::string& local_state)
		{
			// .../AppData/Local/Packages/<name>_<publisher id>/LocalState/ -> .../AppData/Local/Publishers/<publisher id>/games/logs/
			const usz pk = local_state.rfind("/Packages/");
			if (pk == umax)
				return {};
			const usz end = local_state.find('/', pk + 10);
			const std::string family = local_state.substr(pk + 10, end - pk - 10);
			const usz us = family.rfind('_');
			if (us == umax)
				return {};
			return local_state.substr(0, pk) + "/Publishers/" + family.substr(us + 1) + "/games/logs/";
		}

		void open(const std::string& local_state)
		{
			const std::string dir = publisher_logs_dir(local_state);
			if (dir.empty() || !fs::create_path(dir))
				return;
			std::lock_guard lock(mutex);
			path = dir + "PS3 (RPCS3).log";
			file.open(path, fs::rewrite);
		}

		void write_locked(std::string_view text)
		{
			if (!file)
				return;
			if (bytes > (6u << 20))
			{
				file.open(path, fs::rewrite);
				const std::string_view note = "[Game Vault: the log passed 6 MB, older lines left out]\n";
				file.write(note.data(), note.size());
				bytes = note.size();
				repeats.clear();
			}
			file.write(text.data(), text.size());
			bytes += text.size();
		}

		void line(std::string_view text)
		{
			std::lock_guard lock(mutex);
			write_locked(std::string(text) + "\n");
		}

		void log(u64 stamp, const logs::message& msg, std::string_view prefix, std::string_view text) override
		{
			const logs::level lv{msg};
			const std::string_view channel = msg->name ? msg->name : "";
			const bool problem = lv <= logs::level::warning && lv != logs::level::success && lv != logs::level::always;
			// The trackers (RPCS3 Spartan Test, PSYCHOsmurf): why a frame was late, sound running short, video memory,
			// freezes. Notes in RPCS3.log; here too, so they reach the reports (the RSX samples at most 60 a run).
			static std::atomic<u32> s_rsx_samples{0};
			// Game Vault: the 10 s frame rate line ("UWP perf: 28.3 fps | RSX busy ...") every 30 s, so the reports show
			// which games run slow for players (it reached only the telemetry server, which is off in Game Vault).
			static std::atomic<u32> s_perf_lines{0};
			const bool tracker = (text.starts_with("UWP perf:") && s_perf_lines++ % 3 == 0) ||
				text.starts_with("UWP short stalls") || text.starts_with("UWP audio:") ||
				text.starts_with("UWP VRAM") || text.starts_with("UWP stall:") ||
				(text.starts_with("UWP RSX sampled") && s_rsx_samples++ < 60);
			const bool keep = problem || tracker || text.starts_with("UWP:") || (channel == "SYS" && (text.starts_with("Serial:") ||
				text.starts_with("Title:") || text.starts_with("Category:") || text.starts_with("Version:")));
			if (!keep || (channel == "PAT" && lv == logs::level::fatal))
				return;
			static constexpr const char* letters = "AFETSWNT";
			std::string out = std::to_string(stamp / 1000000) + "." + std::to_string(stamp / 1000 % 1000 + 1000).substr(1) +
				" " + letters[static_cast<unsigned>(lv) & 7] + " " + std::string(channel) + ": " + std::string(prefix) +
				std::string(text.substr(0, 2000)) + "\n";
			std::lock_guard lock(mutex);
			if (lv == logs::level::fatal && !crash_marked)
			{
				crash_marked = true;
				write_locked("===== CRASH REPORT (RPCS3) =====\n");
			}
			u32& n = repeats[std::string(channel) + std::string(text.substr(0, 120))];
			if (++n > 20)
				return;
			write_locked(out);
			if (n == 20)
				write_locked("-------- Game Vault: the line above came 20 times; more copies are counted, not written --------\n");
		}

		void sync() override
		{
			std::lock_guard lock(mutex);
			if (file)
				file.sync();
		}
	} g_gv_report;

	// once a minute while a game runs (ticks are 10 ms)
	void gv_report_tick(u32 ticks)
	{
		static u64 s_frames = 0, s_cpu = 0, s_wall = 0;
		static u32 s_minutes = 0;
		if (ticks % 6000)
			return;
		const auto ft = [](const FILETIME& t) { return (u64{t.dwHighDateTime} << 32) | t.dwLowDateTime; };
		FILETIME create, exit, kernel, user, now;
		int cpu_pct = -1;
		if (GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user))
		{
			GetSystemTimeAsFileTime(&now);
			const u64 cpu = ft(kernel) + ft(user), wall = ft(now);
			SYSTEM_INFO info{};
			GetNativeSystemInfo(&info);
			if (s_wall && wall > s_wall)
				cpu_pct = static_cast<int>(100.0 * (cpu - s_cpu) / (wall - s_wall) / std::max<DWORD>(1, info.dwNumberOfProcessors));
			s_cpu = cpu;
			s_wall = wall;
		}
		const u64 frames = g_gv_frames.load();
		UINT64 limit = 0;
		const UINT64 usage = get_app_memory_usage(&limit);
		g_gv_report.line(fmt::format("Game Vault: frame rate %.1f, CPU %d%%, memory %u MB, memory limit %u MB",
			(frames - s_frames) / 60.0, cpu_pct, static_cast<u32>(usage >> 20), static_cast<u32>(limit >> 20)));
		g_gv_report.line(fmt::format("-------- Game Vault: RPCS3 running %u min --------", ++s_minutes));
		s_frames = frames;
	}

	// While a game runs: logs app memory every second when it moved by 64 MB or more, else every 10 s.
	// The console ends an app silently when it goes over its limit, so the log keeps the trend.
	bool g_mem_watch = true; // an empty LocalState/no_mem_watch turns the poll off

	void watch_app_memory(u32 ticks)
	{
		static UINT64 s_last = 0;
		if (ticks % 100 || !g_mem_watch)
			return;
		const u64 start = get_system_time();
		const UINT64 usage = get_app_memory_usage();
		const auto done = [&]() { const u64 t = get_system_time(); rsx::g_uwp_mem_poll_at_us = t; rsx::g_uwp_mem_poll_max_us.fetch_op([&](u64& v) { v = std::max(v, t - start); }); };
		const UINT64 diff = usage > s_last ? usage - s_last : s_last - usage;
		if (diff >= (64ull << 20) || ticks % 1000 == 0)
		{
			s_last = usage;
			log_app_memory("running");
		}
		done();
	}

	// Pick what to boot: first file in LocalState/boot/, else the bundled test ELF (a GCM triangle).
	std::string find_boot_target()
	{
		const std::string boot_dir = g_local_dir + "boot/";
		fs::create_dir(boot_dir);

		for (const auto& entry : fs::dir(boot_dir))
		{
			if (!entry.is_directory && entry.name != "." && entry.name != "..")
			{
				return boot_dir + entry.name;
			}
		}

		return get_package_dir() + "test/gs_gcm_basic_triangle.elf";
	}

	void create_callbacks()
	{
		g_emu_callbacks.update_emu_settings = []() {};
		g_emu_callbacks.save_emu_settings = []()
		{
			Emulator::SaveSettings(g_cfg.to_string(), Emu.GetTitleID());
		};

		g_emu_callbacks.try_to_quit = [](bool force_quit, std::function<void()> on_exit) -> bool
		{
			if (force_quit)
			{
				if (on_exit)
					on_exit();
				g_state = shell_state::finished;
				return true;
			}
			return false;
		};

		g_emu_callbacks.call_from_main_thread = [](std::function<void()> func, atomic_t<u32>* wake_up)
		{
			if (GetCurrentThreadId() == g_main_thread_id)
			{
				func();
				if (wake_up)
				{
					*wake_up = true;
					wake_up->notify_one();
				}
				return;
			}

			std::lock_guard lock(g_main_queue_mutex);
			g_main_queue.emplace_back(std::move(func), wake_up);
		};

		g_emu_callbacks.init_kb_handler = []()
		{
			ensure(g_fxo->init<KeyboardHandlerBase, NullKeyboardHandler>(Emu.DeserialManager()));
		};
		g_emu_callbacks.init_mouse_handler = []()
		{
			ensure(g_fxo->init<MouseHandlerBase, NullMouseHandler>(Emu.DeserialManager()));
		};
		g_emu_callbacks.init_pad_handler = [](std::string_view title_id)
		{
			ensure(g_fxo->init<named_thread<pad_thread>>(nullptr, nullptr, title_id));
		};

		g_emu_callbacks.get_audio = []() -> std::shared_ptr<AudioBackend>
		{
			if (g_cfg.audio.renderer == audio_renderer::xaudio)
			{
				std::shared_ptr<AudioBackend> xaudio = std::make_shared<XAudio2Backend>();
				if (xaudio->Initialized())
					return xaudio;
				sys_log.error("UWP: XAudio2 failed to start, no sound");
			}
			return std::make_shared<NullAudioBackend>();
		};
		g_emu_callbacks.get_audio_enumerator = [](u64) -> std::shared_ptr<audio_device_enumerator> { return std::make_shared<null_enumerator>(); };

		// The RSX thread picks the backend (Vulkan or Null) from g_cfg.video.renderer itself.
		g_emu_callbacks.init_gs_render = [](utils::serial* ar) { rsx::create_render_thread(ar); };
		g_emu_callbacks.close_gs_frame = []() {};
		g_emu_callbacks.get_gs_frame = []() -> std::unique_ptr<GSFrameBase> { return std::make_unique<uwp_gs_frame>(); };
		g_emu_callbacks.replace_gs_frame = []() -> std::unique_ptr<GSFrameBase> { return std::make_unique<uwp_gs_frame>(); };
		g_emu_callbacks.get_camera_handler = []() -> std::shared_ptr<camera_handler_base> { return std::make_shared<null_camera_handler>(); };
		g_emu_callbacks.get_music_handler = []() -> std::shared_ptr<music_handler_base> { return std::make_shared<null_music_handler>(); };

		g_emu_callbacks.get_msg_dialog = []() -> std::shared_ptr<MsgDialogBase> { return {}; };
		g_emu_callbacks.get_osk_dialog = []() -> std::shared_ptr<OskDialogBase> { return {}; };
		// RPCS3 for Game Vault: the save list (pick a save / New Save Data) on RPCS3's own on-screen dialog, as the PC
		// build shows it. With none, every list was "cancelled": Dynasty Warriors: Gundam Reborn asked "continue without
		// saving?" again and again and never saved (2026-11-11).
		g_emu_callbacks.get_save_dialog = []() -> std::unique_ptr<SaveDialogBase> { return std::make_unique<uwp_save_dialog>(); };
		g_emu_callbacks.get_sendmessage_dialog = []() -> std::shared_ptr<SendMessageDialogBase> { return {}; };
		g_emu_callbacks.get_recvmessage_dialog = []() -> std::shared_ptr<RecvMessageDialogBase> { return {}; };
		g_emu_callbacks.get_trophy_notification_dialog = []() -> std::unique_ptr<TrophyNotificationBase> { return {}; };

		g_emu_callbacks.on_run = [](bool)
		{
			{
				std::lock_guard lock(g_frame_mutex);
				g_fatal_text.clear();
			}
			g_state = shell_state::running;
			if (g_gv_link_fsr)
			{
				// after the game's own config was loaded at boot, so Game Vault's choice wins
				g_cfg.video.output_scaling.set(output_scaling_mode::fsr);
				g_gv_report.line("Game Vault: Sharper picture (FSR) on");
				// the strength: RPCS3's RCAS sharpening is already in percent (0..100)
				if (const int pct = g_gv_link_fsr_pct; pct > 0 && pct <= 100)
				{
					g_cfg.video.rcas_sharpening_intensity.set(pct);
					g_gv_report.line(fmt::format("Game Vault: FSR strength %d%%", pct));
				}
			}
			// Game Vault's report tools read these two lines (the same words Xenia and Cemu write)
			g_gv_report.line("Title name: " + Emu.GetTitle());
			g_gv_report.line("Title ID: " + Emu.GetTitleID());
			uwp_telemetry::on_game_started();
			uwp_frontend::on_emulation_started();
		};
		g_emu_callbacks.on_pause = []() {};
		g_emu_callbacks.on_resume = []() {};
		g_emu_callbacks.on_stop = []()
		{
			if (g_state != shell_state::failed)
				g_state = shell_state::finished;
			// The game's session so far as RPCS3.game.log (also copied at the next launch, for runs
			// that end without a stop: the app closed or killed).
			if (const std::string& id = Emu.GetTitleID(); id.size() == 9 && id[0] >= 'A' && id[0] <= 'Z')
			{
				logs::listener::sync_all();
				fs::copy_file(g_android_config_dir + "RPCS3.log", g_android_config_dir + "RPCS3.game.log", true);
			}
			uwp_telemetry::on_game_stopped();
			uwp_frontend::on_emulation_stopped();
		};
		g_emu_callbacks.on_ready = []() {};
		// Called on the Stop Watchdog thread after 10 s (25 s while held). Desktop RPCS3 asks whether to keep
		// waiting. Here F1, GTA V and Portal 2 got the error screen at a normal game exit (.73-.75), with RSX
		// or the pipeline cache saver still busy; saves to the USB drive took up to 34 s in F1. Wait up to a minute;
		// the watchdog is aborted once the stop is through.
		g_emu_callbacks.on_emulation_stop_no_response = [](std::shared_ptr<atomic_t<bool>> closed, int seconds)
		{
			if (closed && *closed)
				return;
			sys_log.error("UWP: stopping the emulator takes more than %d s, waiting up to 60 s", seconds);
			for (int ms = seconds * 1000; ms < 60'000; ms += 100)
			{
				if (thread_ctrl::state() == thread_state::aborting)
				{
					sys_log.warning("UWP: the emulator stopped after about %d s", ms / 1000);
					return;
				}
				thread_ctrl::wait_for(100'000);
			}
			sys_log.fatal("Stopping emulator took too long; some thread has probably deadlocked.");
			g_state = shell_state::failed;
		};
		g_emu_callbacks.on_save_state_progress = [](std::shared_ptr<atomic_t<bool>>, stx::shared_ptr<utils::serial>, stx::atomic_ptr<std::string>*, std::shared_ptr<void>) {};
		g_emu_callbacks.enable_disc_eject = [](bool) {};
		g_emu_callbacks.enable_disc_insert = [](bool) {};
		g_emu_callbacks.on_missing_fw = []() { sys_log.error("UWP: PS3 firmware is not installed."); };
		g_emu_callbacks.handle_taskbar_progress = [](s32, s32) {};

		g_emu_callbacks.get_localized_string = uwp_localized_string;
		g_emu_callbacks.get_localized_u32string = uwp_localized_u32string;
		g_emu_callbacks.get_localized_setting = uwp_localized_setting;
		g_emu_callbacks.get_photo_path = [](std::string_view) -> std::string { return {}; };
		g_emu_callbacks.play_sound = [](const std::string&, std::optional<f32>) {};
		g_emu_callbacks.get_image_info = [](const std::string&, std::string&, s32&, s32&, s32&) { return false; };
		g_emu_callbacks.get_scaled_image = [](const std::string&, s32, s32, s32&, s32&, u8*, bool) { return false; };
		g_emu_callbacks.get_font_dirs = []() { return std::vector<std::string>{get_package_dir() + "fonts/"}; };
		// Discs that carry packages (PS3_GAME/INSDIR, PKGDIR, PS3_EXTRA: MLB 14 and 16, games with an update on the
		// disc) install them at first start, as on a PS3 and in desktop RPCS3. This used to say no, so such a disc
		// stopped with "Game install failed" and RPCS3 fell back to its menu (nwostar 11-15).
		g_emu_callbacks.on_install_pkgs = [](const std::vector<std::string>& pkgs, bool from_optical_drive)
		{
			for (const std::string& pkg : pkgs)
			{
				if (!rpcs3::utils::install_pkg(pkg, from_optical_drive))
				{
					sys_log.error("UWP: could not install %s", pkg);
					return false;
				}
			}
			return true;
		};
		g_emu_callbacks.add_breakpoint = [](u32) {};
		g_emu_callbacks.display_sleep_control_supported = []() { return false; };
		g_emu_callbacks.enable_display_sleep = [](bool) {};
		g_emu_callbacks.check_microphone_permissions = []() {};
		g_emu_callbacks.make_video_source = []() -> std::unique_ptr<video_source> { return nullptr; };
		g_emu_callbacks.enable_gamemode = [](bool) {};
		// Built-in settings for single games, applied unless the game has its own custom config
		// (LocalState/rpcs3/custom_configs/config_<serial>.yml, which test runs use for A/B).
		g_emu_callbacks.get_database_config = [](const std::string& title_id) -> std::string
		{
			struct game_config { std::string_view title_id, why, yaml; };
			static constexpr game_config s_games[]
			{
				// Portal 2: 4 SPURS threads and SPU loop detection measured on the Xbox in a big test chamber
				// (22 -> 27 fps, no slow frames). SPU blocks stay at RPCS3's default (Safe).
				{"BLUS30732", "Portal 2", "Core:\n  SPU Block Size: Safe\n  Max SPURS Threads: 4\n  SPU loop detection: true\n"},
				{"BLES01222", "Portal 2", "Core:\n  SPU Block Size: Safe\n  Max SPURS Threads: 4\n  SPU loop detection: true\n"},
				// Minecraft: PS3 Edition: with the PS3 network Connected and no PSN, a new world sits on
				// "Finalizing" forever (the game's server thread quits right after it starts); offline it
				// generates the world and plays (A/B on the Xbox, 0.1.34.41).
				{"BLES01976", "Minecraft", "Net:\n  Internet enabled: Disconnected\n"},
				{"BLUS31426", "Minecraft", "Net:\n  Internet enabled: Disconnected\n"},
				{"NPEB01899", "Minecraft", "Net:\n  Internet enabled: Disconnected\n"},
				{"NPUB31419", "Minecraft", "Net:\n  Internet enabled: Disconnected\n"},
				// RPCS3 for Game Vault: Blur sits on a black screen after the intro (as the race data loads) until
				// Write Color Buffers is on (RPCS3 wiki/forums; on the Xbox 2026-11-09, BLUS30295: black at ~5 min
				// without it, loads with it). With SPU blocks Mega (the app's default) it then loads forever after
				// the intro (SPUs ~95%, no file read for 8 min); Safe + loop detection reaches the menus, the car
				// choice and the races. Its speed is SPU-bound (all 6 SPUs ~100%): 4 SPURS threads take the menus
				// from 10-13 to 22-27 fps. Without Write Color Buffers (with Safe blocks) no frame is ever shown.
				// Still open: the first race can run out of the 5 GB while it loads (4.7 GB committed).
				{"BLUS30295", "Blur", "Core:\n  SPU Block Size: Safe\n  SPU loop detection: true\n  Max SPURS Threads: 4\nVideo:\n  Write Color Buffers: true\n"},
				{"BLES00759", "Blur", "Core:\n  SPU Block Size: Safe\n  SPU loop detection: true\n  Max SPURS Threads: 4\nVideo:\n  Write Color Buffers: true\n"},
				// RPCS3 for Game Vault: Fuse (Insomniac/EA) asks for its EA online sign-in again every few seconds while
				// the network is Connected without PSN (a pop-up the player can't get rid of); offline it plays. Its
				// levels are pure white without Write Color Buffers (Xbox 2026-11-10, BLUS31040 from a NAS .iso).
				{"BLUS31040", "Fuse", "Net:\n  Internet enabled: Disconnected\nVideo:\n  Write Color Buffers: true\n"},
				{"BLJM60244", "Blur", "Core:\n  SPU Block Size: Safe\n  SPU loop detection: true\n  Max SPURS Threads: 4\nVideo:\n  Write Color Buffers: true\n"},
				// Bleach: Soul Ignition: with 1536 MB its video memory sat at 1152 of the 1228 MB budget and frames
				// froze for 0.7-1.4 s in present and texture upload; with 1024 on the same console 16.4 -> 1.8 slow
				// frames a minute, 30 fps held (Spartan). Only this game: the rest need the 1536.
				{"BCAS20186", "Bleach: Soul Ignition", "Video:\n  Vulkan:\n    VRAM allocation limit (MB): 1024\n"},
				// Demon's Souls: with SPU blocks Mega (the app's default) a SPURS thread stopped on "Unknown STOP code 0x0"
				// (3 consoles, 11-25..12-03), and without Write Color Buffers the 3D world is black (only the HUD shows).
				// Safe + Write Color Buffers (the RPCS3 blog's settings): Xbox 2026-12-03, BLUS30443 from a NAS, tutorial
				// drawn, 30 fps steady (the game's cap) for 3 min of play, no error.
				{"BLUS30443", "Demon's Souls", "Core:\n  SPU Block Size: Safe\nVideo:\n  Write Color Buffers: true\n"},
				{"BLES00932", "Demon's Souls", "Core:\n  SPU Block Size: Safe\nVideo:\n  Write Color Buffers: true\n"},
				{"BCJS30022", "Demon's Souls", "Core:\n  SPU Block Size: Safe\nVideo:\n  Write Color Buffers: true\n"},
				{"BCAS20071", "Demon's Souls", "Core:\n  SPU Block Size: Safe\nVideo:\n  Write Color Buffers: true\n"},
				// Ace Combat Assault Horizon: with Mega SPU blocks a SPURS kernel ran zeroed code ("Unknown STOP code: 0x0")
				// in the first mission (Xbox 2026-12-04, BLUS30613 from a NAS); with Safe it flew on, 19-20 fps
				{"BLUS30613", "Ace Combat Assault Horizon", "Core:\n  SPU Block Size: Safe\n"},
				// Twisted Metal (2012): its own check (a trap at 0x675764) stopped the game at "Initializing online" or at
				// the map load, about every second start (timing); with the internet on it also waited forever on its dead
				// online servers. Traps skipped + internet off + no async memory manager (RPCS3 #19344, the game's
				// loading-screen timing bug): Xbox 2026-12-03, menus, Challenge match, 2 min play, no stop, ~7 fps.
				// Driver Recovery Timeout 10 s (default 1 s): story event 1 waited over 1 s on an RSX semaphore the SPUs release
				// (frames of 1 s), RSX gave up 13 times and then read a broken command buffer (RSXFIFO fetch_u32, stop at 9 min).
				// Players' logs: 39 timeouts in 8 Twisted Metal runs, 3 stopped. Xbox 2026-12-04: same event 5 min, no stop, ~6.6 fps.
				{"BCUS98106", "Twisted Metal", "Core:\n  Stub PPU Traps: 1\nVideo:\n  Disable Asynchronous Memory Manager: true\n  Driver Recovery Timeout: 10000000\nNet:\n  Internet enabled: Disconnected\n"},
				{"BCES01084", "Twisted Metal", "Core:\n  Stub PPU Traps: 1\nVideo:\n  Disable Asynchronous Memory Manager: true\n  Driver Recovery Timeout: 10000000\nNet:\n  Internet enabled: Disconnected\n"},
			};

			for (const auto& game : s_games)
			{
				if (title_id == game.title_id)
				{
					sys_log.always()("UWP: %s (%s): built-in game settings:\n%s", title_id, game.why, game.yaml);
					return std::string(game.yaml);
				}
			}

			// Picture settings from RPCS3's public list of recommended settings per game (made by its testers), for the games
			// not listed above: without Write Color Buffers and the like they draw black, white or missing parts. Players' logs
			// 12-08..12-29: half of the games they play are in it (The Last of Us, GTA V, God of War III, Killzone 2,
			// MotorStorm...). An empty LocalState/no_game_list file switches it off (test runs).
			struct listed_game { char serial[10]; u8 flags; };
			static constexpr listed_game s_listed[]
			{
#include "uwp_game_settings.inc"
			};
			std::string lookup = title_id;
			if (fs::file f{g_local_dir + "listed_as"}) // test runs: "<serial of the game> <serial to look up>"
				if (const std::string text = f.to_string(); text.size() >= 19 && text.starts_with(title_id + " "))
					lookup = text.substr(10, 9);
			const auto it = std::lower_bound(std::begin(s_listed), std::end(s_listed), lookup, [](const listed_game& g, const std::string& id) { return id.compare(g.serial) > 0; });
			if (it == std::end(s_listed) || lookup != it->serial || fs::is_file(g_local_dir + "no_game_list"))
				return {};

			static constexpr const char* s_names[] = {"Write Color Buffers", "Read Color Buffers", "Write Depth Buffer", "Read Depth Buffer", "Handle RSX Memory Tiling", "Relaxed ZCULL Sync", "Accurate ZCULL stats"}; // the last one: off
			std::string yaml = "Video:\n";
			for (usz i = 0; i < std::size(s_names); i++)
				if (it->flags & (1 << i))
					fmt::append(yaml, "  %s: %s\n", s_names[i], i == std::size(s_names) - 1 ? "false" : "true");
			sys_log.always()("UWP: %s: picture settings from RPCS3's game list:\n%s", title_id, yaml);
			return yaml;
		};

		// Desktop resolves paths with Qt's canonicalFilePath (forward slashes, no trailing slash,
		// empty if missing). Boot code relies on that, e.g. "/dev_flash" + path.substr(resolved
		// dev_flash size) for firmware executables, which lost its '/' with the default callback.
		g_emu_callbacks.resolve_path_may_not_exist = [](std::string_view sv) -> std::string
		{
			std::string path(sv);
			std::replace(path.begin(), path.end(), '\\', '/');
			while (path.size() > 1 && path.back() == '/' && !(path.size() == 3 && path[1] == ':'))
				path.pop_back();
			return path;
		};
		g_emu_callbacks.resolve_path = [](std::string_view sv) -> std::string
		{
			if (!fs::exists(std::string(sv)))
				return {};
			return g_emu_callbacks.resolve_path_may_not_exist(sv);
		};
	}

	DWORD WINAPI emulator_thread(void*)
	{
		{
			boot_step("");
			g_local_dir = get_local_state_dir();
			boot_step("local folder");

			// Desktop RPCS3 starts Winsock in main(); without it every guest socket call fails
			// with WSANOTINITIALISED (10093), which sys_net treats as fatal (seen in the XMB).
			{
				WSADATA wsa_data{};
				const int wsa_res = ::WSAStartup(MAKEWORD(2, 2), &wsa_data);
				if (wsa_res != 0)
					OutputDebugStringA("UWP: WSAStartup failed\n");
			}
			boot_step("network");
			{
				const std::string guard_log = g_local_dir + "heap_guard.log";
				// Kept for telemetry: the guard fails fast, so its log is the only record of such an end.
				fs::rename(guard_log, g_local_dir + "heap_guard.prev.log", true);
				std::wstring wpath(guard_log.size() + 1, L'\0');
				wpath.resize(::MultiByteToWideChar(CP_UTF8, 0, guard_log.c_str(), -1, wpath.data(), static_cast<int>(wpath.size())));
				uwp_heap_guard_open_log(wpath.c_str());
			}
			boot_step("heap log");
			g_android_executable_dir = get_package_dir();
			boot_step("package folder");
			g_android_config_dir = g_local_dir + "rpcs3/";
			const std::string storage_note = choose_cache_dir();
			boot_step("choosing the cache folder");
			fs::create_path(g_android_config_dir);
			fs::create_path(g_android_cache_dir);

			// Overlay UI icons ship in the package; RPCS3 looks for them in its config dir.
			const std::string icons_src = get_package_dir() + "Icons/ui/";
			const std::string icons_dst = g_android_config_dir + "Icons/ui/";
			fs::create_path(icons_dst);
			for (const auto& entry : fs::dir(icons_src))
			{
				if (!entry.is_directory && !fs::is_file(icons_dst + entry.name))
					fs::copy_file(icons_src + entry.name, icons_dst + entry.name, false);
			}

			boot_step("icons");
			// Keep the previous run's logs: after a crash the app is usually started again, which used
			// to overwrite the only record of it.
			fs::rename(g_android_config_dir + "RPCS3.log", g_android_config_dir + "RPCS3.prev.log", true);
			fs::rename(g_local_dir + "mesa.log", g_local_dir + "mesa.prev.log", true);
			fs::rename(g_local_dir + "memory.log", g_local_dir + "memory.prev.log", true);
			// The last run that booted a game is also kept as RPCS3.game.log, so app restarts and
			// menu-only runs after a play session don't rotate its log away.
			if (fs::file prev{g_android_config_dir + "RPCS3.prev.log"})
			{
				static constexpr std::string_view marker = "} SYS: Serial: ";
				std::string buf(4 << 20, '\0');
				usz keep = 0;
				bool game = false;
				while (!game)
				{
					const usz n = prev.read(buf.data() + keep, buf.size() - keep);
					if (!n)
						break;
					const std::string_view view(buf.data(), keep + n);
					for (usz pos = view.find(marker); pos != umax && !game; pos = view.find(marker, pos + 1))
						game = pos + marker.size() < view.size() && view[pos + marker.size()] >= 'A' && view[pos + marker.size()] <= 'Z';
					keep = std::min<usz>(view.size(), marker.size());
					std::memmove(buf.data(), view.data() + view.size() - keep, keep);
				}
				prev.close();
				if (game)
					fs::copy_file(g_android_config_dir + "RPCS3.prev.log", g_android_config_dir + "RPCS3.game.log", true);
			}
			boot_step("old logs");
			static std::unique_ptr<logs::listener> log_file = logs::make_file_listener(g_android_config_dir + "RPCS3.log", 256 * 1024 * 1024);
			// Hands the lines logged so far to the file and stops the logger keeping a copy of every
			// line in memory, which it does until set_init (desktop RPCS3 calls it in main). Without
			// it the app's memory grew by every log line ever written: 1.3 -> 4.2 GB in 2 minutes of
			// a TTY-heavy test program until the app was killed, and slowly in every game.
			logs::set_init({});
			boot_step("new log");
			sys_log.always()("UWP: %s", storage_note);
			sys_log.always()("UWP: %s", place_hdd());
			boot_step("choosing the hard drive folder");

			// Any fatal log line (e.g. a dying RSX thread, which doesn't stop the emulator) turns the screen red.
			// Except the patch engine's (PAT): it logs a broken user patch.yml as fatal, skips that file and the
			// game runs on. Seen on .75-.77: an undefined YAML anchor covered the running XMB and every game with
			// the error screen and was reported as a crash at each start.
			struct fatal_listener final : logs::listener
			{
				void log(u64, const logs::message& msg, std::string_view prefix, std::string_view text) override
				{
					if (logs::level{msg} == logs::level::fatal && !(msg->name && std::string_view{msg->name} == "PAT"))
					{
						{
							std::lock_guard lock(g_frame_mutex);
							if (g_fatal_text.empty())
								g_fatal_text = fmt::format("%s%s", prefix, text.substr(0, 600));
						}
						g_state = shell_state::failed;
						uwp_telemetry::on_fatal(fmt::format("%s%s", prefix, text.substr(0, 600)));
					}
				}
			};
			static fatal_listener s_fatal_listener;
			logs::listener::add(&s_fatal_listener);
			g_gv_report.open(g_local_dir);
			boot_step("report log");
			logs::listener::add(&g_gv_report);

			// Mesa's own messages (shader compiler, D3D12 failures) go to stderr; keep them in LocalState.
			if (FILE* f = std::freopen((g_local_dir + "mesa.log").c_str(), "w", stderr))
				std::setvbuf(f, nullptr, _IONBF, 0);
			boot_step("driver log");
			_putenv_s("MESA_LOG_LEVEL", "info");
			// D3D12 debug layer for Dozen only on request (LocalState/d3d12_debug). On the Xbox it is
			// only partly present and runs since it was enabled by default (builds 12-18) hit heap corruption.
			if (fs::is_file(g_local_dir + "d3d12_debug"))
				_putenv_s("DZN_DEBUG", "d3d12");
			// VK_EXT_external_memory_host (D3D12 heaps opened on PS3 memory) only on request
			// (LocalState/ext_host_mem) while it is a suspect for the startup heap corruption.
			if (fs::is_file(g_local_dir + "ext_host_mem"))
				_putenv_s("DZN_EXT_HOST_MEM", "1");
			g_uwp_gpu_lost = &uwp_d3d12_device_lost;
			// Dozen reuses command buffers' internal D3D12 buffers; LocalState/no_dzn_bufpool turns that off (A/B).
			if (fs::is_file(g_local_dir + "no_dzn_bufpool"))
				_putenv_s("DZN_NO_BUFPOOL", "1");
			// Dozen can cut descriptor heaps from shared blocks and hand them round, which ends most hiccups of 100 to 500 ms.
			// OFF: with it Earth Defense Force 2025 hung the GPU while a mission loaded in 10 of 11 runs (the console then
			// ends the app), without it in none; each half alone lived, the cause is not known. For tests only:
			// LocalState/heap_blocks turns it on, with the words cpu, gpu (leave out that half) or clear (do not wipe).
			if (fs::file f{g_local_dir + "heap_blocks"})
			{
				const std::string what = f.to_string();
				_putenv_s("DZN_NO_HEAP_BLOCKS", what.empty() ? "none" : what.c_str());
				sys_log.always()("UWP: descriptor heap blocks ON (test), without: %s", what.empty() ? "nothing" : what);
			}
			else
			{
				_putenv_s("DZN_NO_HEAP_BLOCKS", "1");
			}
			// Replays each self-contained D3D12 call on a scratch list to name the one that breaks a command list
			// (Close E_INVALIDARG, shown as VK_ERROR_OUT_OF_HOST_MEMORY). Slow; LocalState/dzn_probe for one repro.
			if (fs::is_file(g_local_dir + "dzn_probe"))
				_putenv_s("DZN_PROBE", "0");

			// Errors and warnings from the Vulkan driver (Mesa Dozen), with Mesa's source file:line.
			uwp_vkshim_log = [](const char* where, const char* text)
			{
				vk_drv_log.error("%s: %s", where, text);
			};

			boot_step("switches");
			sys_log.always()("RPCS3 UWP shell starting, version %s", uwp_update::app_version());
			sys_log.always()("%s", utils::get_system_info());
			log_app_memory("startup");
			{
				// Desktop functions LLVM imports are bound at runtime (uwp_lazyimports.c); list the missing ones.
				char missing[2048];
				uwp_lazy_report(missing, sizeof(missing));
				sys_log.always()("UWP: system functions missing on this device (calls fail): %s", missing[0] ? missing : "none");
			}

			thread_ctrl::set_native_priority(0);
			g_main_thread_id = GetCurrentThreadId();
			create_callbacks();

			Emu.SetSupportedRenderers({video_renderer::null, video_renderer::vulkan});
			Emu.SetHasGui(false);
			Emu.SetHeadless(false); // headless mode would force the null renderer
			Emu.SetUsr("00000001");
			Emu.Init();

			// Always Vulkan through Mesa's Dozen (D3D12). Emu.Init's default renderer is Null, so a fresh
			// config.yml says Null; it must not be taken as a choice. An empty LocalState/null_renderer
			// file forces the null renderer for CPU-only tests.
			const bool use_null = fs::is_file(g_local_dir + "null_renderer");
			g_cfg.video.renderer.set(use_null ? video_renderer::null : video_renderer::vulkan);
			sys_log.always()("UWP: renderer: %s", g_cfg.video.renderer.get());
			// XAudio2 sound; an empty LocalState/null_audio file turns it off.
			const bool null_audio = fs::is_file(g_local_dir + "null_audio");
			g_cfg.audio.renderer.set(null_audio ? audio_renderer::null : audio_renderer::xaudio);
			sys_log.always()("UWP: audio: %s", null_audio ? "null" : "XAudio2");
			// Controllers 1-4 as PS3 pads 1-4 (written once; the XMB and games read it at boot).
			uwp_input_default_config();
			uwp_input_load_script(g_local_dir + "autopress");
			g_cfg.audio.music.set(music_handler::null);
			g_cfg.io.camera.set(camera_handler::null);

			// PPU and SPU on the LLVM recompilers when LLVM is linked, else the interpreters. SPU LLVM
			// nearly doubled GTA V's frame rate over ASMJIT (5.7 -> 10-11 fps) once its cache was warm.
			// Empty files in LocalState switch decoders for tests: ppu_interpreter, spu_interpreter,
			// spu_asmjit, or interpreter (both interpreters).
			const bool all_interp = fs::is_file(g_local_dir + "interpreter");
			const bool spu_interp = all_interp || fs::is_file(g_local_dir + "spu_interpreter");
#ifdef LLVM_AVAILABLE
			const bool ppu_llvm = !all_interp && !fs::is_file(g_local_dir + "ppu_interpreter");
			const bool spu_llvm = !spu_interp && !fs::is_file(g_local_dir + "spu_asmjit");
#else
			const bool ppu_llvm = false, spu_llvm = false;
#endif
			g_cfg.core.ppu_decoder.set(ppu_llvm ? ppu_decoder_type::llvm : ppu_decoder_type::_static);
			g_cfg.core.spu_decoder.set(spu_interp ? spu_decoder_type::_static : spu_llvm ? spu_decoder_type::llvm : spu_decoder_type::asmjit);
			// 8 LLVM threads peaked at 4.4 of the 5 GB while the XMB compiled; use 6 unless set.
			if (g_cfg.core.llvm_threads == 0)
				g_cfg.core.llvm_threads.set(6);
			sys_log.always()("UWP: PPU decoder: %s, SPU decoder: %s, LLVM threads: %u",
				g_cfg.core.ppu_decoder.get(), g_cfg.core.spu_decoder.get(), g_cfg.core.llvm_threads.get());
			// PPU/SPU compile jobs wait while less than this is left of the app's memory (MB, default 1280).
			rpcs3::utils::g_uwp_app_memory = [](u64* limit) -> u64 { return get_app_memory_usage(reinterpret_cast<UINT64*>(limit)); };
			if (fs::file f{g_local_dir + "compile_headroom"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v <= 4096)
					rpcs3::utils::uwp_compile_gate::headroom_mb = v;
			}
			if (fs::file f{g_local_dir + "compile_job_mb"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v <= 4096)
					rpcs3::utils::uwp_compile_gate::job_mb = v;
			}
			sys_log.always()("UWP: compile memory headroom: %u MB + %u MB per running job", rpcs3::utils::uwp_compile_gate::headroom_mb, rpcs3::utils::uwp_compile_gate::job_mb);
			// SPU LLVM background compile workers (RPCS3 picks 2 for 8 threads). LocalState/spu_workers
			// holds another count (1-8); 0 gives RPCS3's.
			if (fs::file f{g_local_dir + "spu_workers"})
			{
				g_uwp_spu_llvm_workers = std::min<u32>(static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10)), 8);
			}
			sys_log.always()("UWP: SPU LLVM background compile workers: %s", g_uwp_spu_llvm_workers ? std::to_string(g_uwp_spu_llvm_workers) : std::string("RPCS3 default"));
			// Seconds the SPU cache may be built for at game start (SPUCommonRecompiler.cpp); 0 = no limit.
			if (fs::file f{g_local_dir + "spu_boot_seconds"})
			{
				g_uwp_spu_boot_seconds = std::min<u32>(static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10)), 3600);
			}
			sys_log.always()("UWP: SPU cache build at start: %s", g_uwp_spu_boot_seconds ? fmt::format("up to %u s", g_uwp_spu_boot_seconds) : std::string("no limit"));
			// Desktop RPCS3 raises the system timer resolution (rpcs3.cpp); without it every short
			// sleep and timeout of the emulated threads lasts a whole timer tick. Measured below
			// before and after. An empty LocalState/default_timer file leaves it alone.
			{
				const auto measure_us = []()
				{
					const u64 start = get_system_time();
					for (int i = 0; i < 20; i++)
						::Sleep(1);
					return (get_system_time() - start) / 20.;
				};
				using query_fn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
				using set_fn = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
				const auto query = reinterpret_cast<query_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtQueryTimerResolution"));
				const auto set = reinterpret_cast<set_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtSetTimerResolution"));
				ULONG min_res = 0, max_res = 0, cur_res = 0, new_res = 0;
				const bool queried = query && query(&min_res, &max_res, &cur_res) == 0;
				const f64 before = measure_us();
				const bool raised = queried && set && !fs::is_file(g_local_dir + "default_timer") && set(max_res, TRUE, &new_res) == 0;
				sys_log.always()("UWP: timer resolution %.2f ms (range %.2f-%.2f ms)%s; Sleep(1) took %.0f us before, %.0f us after",
					cur_res / 10000., max_res / 10000., min_res / 10000., raised ? fmt::format(", raised to %.2f ms", new_res / 10000.) : std::string(queried ? ", left as is" : ", query unavailable"),
					before, raised ? measure_us() : before);
			}
			// RSX thread sleeps instead of spinning while the game gives it nothing to do (us per check,
			// default 200 in RSXFIFO.cpp; "0" spins as RPCS3 does).
			if (fs::file f{g_local_dir + "rsx_idle_sleep"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				rsx::g_uwp_rsx_idle_sleep_us = std::min<u32>(v, 2000);
			}
			rsx::g_uwp_rsx_nap_wake = !fs::is_file(g_local_dir + "rsx_nap_plain");
			sys_log.always()("UWP: RSX idle sleep: %u us (%s)", rsx::g_uwp_rsx_idle_sleep_us, rsx::g_uwp_rsx_nap_wake ? "ends at a guest request" : "plain");
			// The FIFO cache line holding PUT is copied without the atomic re-read (RSXFIFO.cpp).
			rsx::g_uwp_fifo_partial_line = !fs::is_file(g_local_dir + "fifo_partial_line_atomic");
			sys_log.always()("UWP: FIFO line at PUT: %s", rsx::g_uwp_fifo_partial_line ? "plain copy" : "atomic re-read");
			rsx::g_uwp_fifo_retry_cap = !fs::is_file(g_local_dir + "fifo_no_retry_cap");
			sys_log.always()("UWP: FIFO busy lines: %s", rsx::g_uwp_fifo_retry_cap ? "plain copy after 50 us" : "re-read until stable");
			if (fs::file f{g_local_dir + "usleep_spin"})
			{
				const u64 v = std::strtoull(f.to_string().c_str(), nullptr, 10);
				g_uwp_usleep_spin_us = std::clamp<u64>(v, 1, 5000);
			}
			sys_log.always()("UWP: usleep spin: last %u us", g_uwp_usleep_spin_us);
			// Color MSAA through draw passes on Dozen (VKResolveHelper.h); an empty LocalState/no_gfx_msaa turns MSAA off as before
			vk::g_uwp_gfx_msaa_allowed = !fs::is_file(g_local_dir + "no_gfx_msaa");
			// Off by default: in Ace Combat AH the copy ran ahead each frame but the read-backs cost the same (12-11 night).
			vk::g_uwp_rt_readahead = fs::is_file(g_local_dir + "rt_readahead");
			sys_log.always()("UWP: render targets read back every frame are copied ahead: %s", vk::g_uwp_rt_readahead ? "yes" : "no");
			// RSX wait before a user command event (sys_rsx.cpp): ms, default 20; 1000 = RPCS3's
			if (fs::file f{g_local_dir + "user_cmd_wait_ms"})
			{
				g_uwp_user_cmd_wait_ms = std::clamp<u64>(std::strtoull(f.to_string().c_str(), nullptr, 10), 1, 1000);
			}
			g_uwp_user_cmd_shared = fs::is_file(g_local_dir + "user_cmd_shared");
			sys_log.always()("UWP: RSX user commands: %s", g_uwp_user_cmd_shared ? fmt::format("one shared word, wait up to %u ms", g_uwp_user_cmd_wait_ms) : std::string("each in its own event"));
			// Timer for guest usleep (lv2.cpp): 30 sleeps of 500 us. The worst lateness (+100 us) becomes the slack the
			// timer leaves to spinning; used if under 1.5 ms. On the Xbox (1 ms ticks) a 1.5 ms usleep then sleeps ~0.4 ms
			// and spins the rest, instead of spinning all of it. LocalState/no_hires_timer: spin as before.
			{
				bool ok = true;
				u64 worst = 0, total = 0;
				for (int i = 0; i < 30 && ok; i++)
				{
					const u64 t0 = get_system_time();
					ok = uwp_hires_sleep(500);
					const u64 late = get_system_time() - t0 > 500 ? get_system_time() - t0 - 500 : 0;
					worst = std::max(worst, late);
					total += late;
				}
				g_uwp_hires_sleep = ok && worst < 1400 && !fs::is_file(g_local_dir + "no_hires_timer");
				g_uwp_hires_slack_us = g_uwp_hires_sleep ? std::max<u64>(worst + 100, 30) : 0;
				sys_log.always()("UWP: precise timer: %s; 500 us sleeps late by %.0f us average, %u worst -> guest usleep %s", ok ? "yes" : "no",
					total / 30., worst, g_uwp_hires_sleep ? fmt::format("sleeps on it, spins the last %u us", g_uwp_hires_slack_us) : std::string("spins as before"));
			}
			if (fs::file f{g_local_dir + "usleep_host_under"})
			{
				g_uwp_usleep_host_under = std::min<u64>(std::strtoull(f.to_string().c_str(), nullptr, 10), 100000);
				g_uwp_usleep_auto = false;
			}
			g_uwp_host_wait_plain = fs::is_file(g_local_dir + "host_wait_plain");
			sys_log.always()("UWP: guest usleeps under %s wait on the %s", g_uwp_usleep_auto ? std::string("1 ms while under 55 fps (auto)") : fmt::format("%u us", g_uwp_usleep_host_under), g_uwp_host_wait_plain || !g_uwp_hires_sleep ? "OS" : "1 ms timer");
			// Off by default: on .51 CreatePipelineLibrary removed the D3D12 device on the Xbox.
			g_uwp_pso_library = fs::is_file(g_local_dir + "pso_library") && !fs::is_file(g_local_dir + "no_pso_library");
			sys_log.always()("UWP: D3D12 PSO library: %s", g_uwp_pso_library ? "on" : "off");
			// Saved pipelines build in the background while the game starts (rsx_cache.h). An empty
			// LocalState/shader_preload_wait file brings back the wait at boot; LocalState/shader_bg_workers = 1-8.
			// SPU delay penalty: see SPUThread.cpp acquire_pc_address. Default set from the 12-15 A/B.
			g_uwp_spu_penalty_us = g_uwp_spu_penalty_default_us;
			if (fs::file pf{g_local_dir + "spu_penalty_us"})
				g_uwp_spu_penalty_us = std::min<u64>(std::strtoull(pf.to_string().c_str(), nullptr, 10), 100000);
			sys_log.always()("UWP: SPU delay penalty wait: %s", g_uwp_spu_penalty_us == umax ? std::string("RPCS3's (ms sleeps)") : fmt::format("%u us", g_uwp_spu_penalty_us));
			// 12-16 (Twisted Metal, one SPU on the critical path): penalty waiters sleep until woken instead of a yield loop
			// (LocalState/spu_penalty_yield = old loop), and only SPUs repeating the same MFC command are held back
			// (LocalState/spu_penalty_all = every SPU, as RPCS3). Both only matter with "Preferred SPU Threads" above 0.
			g_uwp_spu_penalty_block = !fs::is_file(g_local_dir + "spu_penalty_yield");
			g_uwp_spu_penalty_repeat_only = !fs::is_file(g_local_dir + "spu_penalty_all");
			sys_log.always()("UWP: SPU delay penalty: %s, holds back %s", g_uwp_spu_penalty_block ? "sleeps until woken" : "yield loop",
				g_uwp_spu_penalty_repeat_only ? "only SPUs repeating an MFC command" : "every SPU (RPCS3)");
			// SPU LLVM indirect branch cache (SPULLVMRecompiler.cpp): returns and BISL calls jump to the program last
			// entered at that PC (its code check still runs). LocalState/spu_no_branch_cache = every one through the dispatcher.
			g_uwp_spu_branch_cache = !fs::is_file(g_local_dir + "spu_no_branch_cache");
			sys_log.always()("UWP: SPU indirect branch cache: %s", g_uwp_spu_branch_cache ? "on" : "off");
			g_uwp_shader_bg_load = !fs::is_file(g_local_dir + "shader_preload_wait");
			if (fs::file f{g_local_dir + "shader_bg_workers"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v >= 1 && v <= 8)
					g_uwp_shader_bg_workers = v;
			}
			sys_log.always()("UWP: saved pipelines: %s", g_uwp_shader_bg_load ? fmt::format("built in the background, %u workers", g_uwp_shader_bg_workers) : std::string("built before the game starts"));
			// 12-16: keep that background build out of the gameplay (VKPipelineCompiler.cpp)
			g_uwp_shader_bg_yield = !fs::is_file(g_local_dir + "shader_bg_always");
			g_uwp_shader_bg_cap = !fs::is_file(g_local_dir + "shader_bg_all");
			g_uwp_shader_demand_first = !fs::is_file(g_local_dir + "shader_demand_plain");
			if (fs::file f{g_local_dir + "shader_bg_play_workers"})
				g_uwp_shader_bg_play_workers = std::min<u32>(static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10)), 8);
			if (fs::file f{g_local_dir + "shader_bg_play_draws"})
				g_uwp_shader_bg_play_draws = std::max<u32>(static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10)), 1);
			g_uwp_chain_dir = g_local_dir;
			// SPU PUTs to memory the RSX has not mapped skip the RSX I/O locks (SPUThread.cpp); LocalState/dma_rsx_lock_all = always lock
			g_uwp_dma_rsx_lock_all = fs::is_file(g_local_dir + "dma_rsx_lock_all");
			sys_log.always()("UWP: SPU PUT RSX locks: %s", g_uwp_dma_rsx_lock_all ? "every PUT (RPCS3)" : "only for memory the RSX has mapped");
			g_uwp_mem_breakdown_always = fs::is_file(g_local_dir + "mem_breakdown_always");
			sys_log.always()("UWP: memory breakdown in the log: %s", g_uwp_mem_breakdown_always ? "always" : "not while the game is played");
			if (fs::is_file(g_local_dir + "handoff_stats"))
				uwp_log_cpu_topology();
			g_uwp_pso_times = fs::is_file(g_local_dir + "pso_times");
			sys_log.always()("UWP: background pipeline build: %s; %s; pipelines the game waits for: %s",
				g_uwp_shader_bg_yield ? fmt::format("%u workers in frames of %u+ draws, stops while the game needs one", g_uwp_shader_bg_play_workers, g_uwp_shader_bg_play_draws) : std::string("all workers always"),
				g_uwp_shader_bg_cap ? "up to the pipeline limit, newest first" : "all of them",
				g_uwp_shader_demand_first ? "normal priority, least busy worker" : "low priority, workers in turn");
			g_mem_watch = !fs::is_file(g_local_dir + "no_mem_watch");
			sys_log.always()("UWP: app memory poll every second: %s", g_mem_watch ? "on" : "off");
			g_uwp_um_wait = fs::is_file(g_local_dir + "um_wait");
			sys_log.always()("UWP: CPU waitx %d, waitpkg %d; short sleeps %s", +utils::has_waitx(), +utils::has_waitpkg(),
				g_uwp_um_wait && utils::has_um_wait() ? "pause the core (um_wait)" : utils::has_appropriate_um_wait() ? "pause the core" : "yield");
			g_uwp_config_override_path = g_local_dir + "config_override.yml";
			// Stencil masks and depth bias are baked into the Vulkan pipelines so Dozen builds their
			// D3D12 PSOs in the background, not at the draw (hiccups in Portal 2). An empty
			// LocalState/dynamic_stencil_bias file brings back RPCS3's dynamic state.
			g_uwp_static_pipeline_state = !fs::is_file(g_local_dir + "dynamic_stencil_bias");
			g_uwp_rsx_flag_dir = g_local_dir;
			sys_log.always()("UWP: stencil masks and depth bias as %s state", g_uwp_static_pipeline_state ? "pipeline" : "dynamic");
			// New shaders' SPIR-V compile on the pipeline compiler threads, not the RSX thread
			// (VKProgramPipeline.cpp). An empty LocalState/sync_shader_compile file keeps it on RSX.
			g_uwp_deferred_shader_compile = !fs::is_file(g_local_dir + "sync_shader_compile");
			sys_log.always()("UWP: shader SPIR-V compile on %s", g_uwp_deferred_shader_compile ? "the pipeline compiler threads" : "the RSX thread");
			// Each frame's 8 MB copy to the shell runs on a thread of its own, not the RSX thread
			// (swapchain_uwp.hpp). An empty LocalState/sync_present_copy file keeps it on RSX.
			vk::g_uwp_async_present_copy = !fs::is_file(g_local_dir + "sync_present_copy");
			sys_log.always()("UWP: frame copy to the shell on %s", vk::g_uwp_async_present_copy ? "its own thread" : "the RSX thread");
			// Large textures upload through the upload ring, not through DMA blocks that only grow (VKTexture.cpp).
			// An empty LocalState/texture_dma_upload file brings back RPCS3's DMA-block ("zero-copy") uploads.
			vk::g_uwp_texture_dma_upload = fs::is_file(g_local_dir + "texture_dma_upload");
			sys_log.always()("UWP: texture uploads through %s", vk::g_uwp_texture_dma_upload ? "DMA blocks (RPCS3)" : "the upload ring");
			// LLVM precompilation compiles every module in dev_flash (~580) before the XMB starts:
			// 36+ minutes on the first boot on the Xbox. Without it only the modules that load get
			// compiled (the rest when first used). An empty LocalState/precompile file turns it on.
			g_cfg.core.llvm_precompilation.set(fs::is_file(g_local_dir + "precompile"));
			// SPU block size: Safe, RPCS3's own default (it was Mega, measured only on the XMB). With Mega, Demon's Souls,
			// Ace Combat Assault Horizon and Journey stopped on "Unknown STOP code 0x0", and 10 per-game Safe entries had
			// piled up. 12-05 A/B on the Series X, warm caches: Twisted Metal 7.7 vs 7.6 fps, Dragon's Crown and Earth
			// Defense Force 2025 59.9 both, no stops (PSYCHOsmurf / Spartan Test's finding). A game shown to need Mega
			// can get it back with a built-in entry "Core:\n  SPU Block Size: Mega\n".
			g_cfg.core.spu_block_size.set(spu_block_size_type::safe);
			// Preferred SPU threads 2 (RPCS3: 0 = no limit). SPURS kernels all poll at the same SPU code, and on the 8 threads
			// the Xbox gives the app they crowd out the threads doing work. 12-11 night A/B on the Series S, Ace Combat AH
			// menu: 22.4 -> 28.0 fps with the automatic usleep mode, no freezes; Dragon's Crown and EDF 2025 stay at 59.9.
			// 3 was worse (20.3, swings). LocalState/pref_spu_auto keeps RPCS3's 0.
			if (!fs::is_file(g_local_dir + "pref_spu_auto"))
				g_cfg.core.preferred_spu_threads.set(2);
			// The shader interpreter costs ~1.5 GB of the 5 GB and ~20 s of XMB load on the Xbox,
			// with no fps gain; Relaxed ZCULL Sync only for the games listed with it (uwp_game_settings.inc).
			g_cfg.video.shadermode.set(shader_mode::async_recompiler);
			g_cfg.video.relaxed_zcull_sync.set(false);
			// Dozen reports 4 GB of video memory, but on the Xbox it comes out of the app's 5 GB, so
			// the texture and surface caches only start evicting long after the app is out of memory
			// (Watch Dogs). Cap it; LocalState/vram_limit holds another size in MB (256-65536).
			{
				// 1536 for every game. 0.1.35.1630 used 1024 for all of them (Spartan, for Bleach Soul Ignition's
				// freezes), and many games then stopped with "Unreachable ... mem_allocator_vma::alloc()": their
				// surfaces and textures need 700-900 MB, over the 819 MB budget that 1024 leaves (players, 11-24).
				// Bleach keeps 1024 through its built-in game settings (get_database_config).
				u32 vram_mb = 1536;
				if (fs::file f{g_local_dir + "vram_limit"})
				{
					const std::string text = f.to_string();
					const u32 v = static_cast<u32>(std::strtoul(text.c_str(), nullptr, 10));
					if (v >= 256 && v <= 65536)
						vram_mb = v;
				}
				g_cfg.video.vk.vram_allocation_limit.set(vram_mb);
				sys_log.always()("UWP: VRAM allocation limit: %u MB", vram_mb);
			}
			// Largest descriptor subpool per shader program (RPCS3 default 4096 sets); test switch.
			if (fs::file f{g_local_dir + "desc_pool_max"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v >= 16 && v <= 4096)
					g_uwp_desc_pool_max = v;
				sys_log.always()("UWP: descriptor pool max sets: %u", g_uwp_desc_pool_max);
			}
			// Live graphics pipelines kept before idle ones are evicted (0 = keep all, as upstream).
			if (fs::file f{g_local_dir + "pipeline_limit"})
			{
				g_uwp_pipeline_limit = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
			}
			sys_log.always()("UWP: pipeline limit: %u", g_uwp_pipeline_limit);
			// PS3 networking: RPCS3 ships with the network "Disconnected"; turn it on once so the XMB
			// and games see an internet connection (the menu's Network setting can switch it off again,
			// which then sticks). PSN stays off until an RPCN login succeeds (Settings > RPCN account).
			if (!fs::is_file(g_local_dir + "net_default_set"))
			{
				g_cfg.net.net_active.set(np_internet_status::enabled);
				fs::write_file(g_local_dir + "net_default_set", fs::rewrite, std::string_view("1"));
			}
			// An empty LocalState/no_network file forces it off for test runs (back on once removed).
			if (fs::is_file(g_local_dir + "no_network"))
			{
				g_cfg.net.net_active.set(np_internet_status::disabled);
				fs::write_file(g_local_dir + "net_forced_off", fs::rewrite, std::string_view("1"));
			}
			else if (fs::is_file(g_local_dir + "net_forced_off"))
			{
				g_cfg.net.net_active.set(np_internet_status::enabled);
				fs::remove_file(g_local_dir + "net_forced_off");
			}
			sys_log.always()("UWP: network: %s, PSN: %s", g_cfg.net.net_active.get(), g_cfg.net.psn_status.get());

			// Stats overlay (menu Settings toggle, off by default): top right, PS3 firmware font sized
			// for a TV. Full detail (FPS, CPU, GPU) is the default once; the menu can change it.
			g_cfg.video.perf_overlay.position.set(screen_quadrant::top_right);
			g_cfg.video.perf_overlay.font_size.set(14);
			g_cfg.video.perf_overlay.margin_x.set(3);
			g_cfg.video.perf_overlay.margin_y.set(4);
			g_cfg.video.perf_overlay.opacity.set(90); // the XMB clock under it showed through at 70
			if (!fs::is_file(g_local_dir + "stats_overlay_defaults"))
			{
				g_cfg.video.perf_overlay.level.set(detail_level::high);
				fs::write_file(g_local_dir + "stats_overlay_defaults", fs::rewrite, std::string_view{"1"});
			}

			// An early PPU test wrote dev_hdd0/game/TEST12345 without a PARAM.SFO, which the
			// XMB lists as "Corrupted Data"; Device Portal cannot delete folders, so drop it here.
			const std::string stray_game = g_cfg_vfs.get(g_cfg_vfs.dev_hdd0) + "game/TEST12345";
			if (fs::is_dir(stray_game) && !fs::is_file(stray_game + "/PARAM.SFO"))
				sys_log.always()("UWP: removing stray %s: %s", stray_game, fs::remove_all(stray_game));

			Emulator::SaveSettings(g_cfg.to_string(), {});

			// Opt-in log uploads (asked on the first start); reports a previous run that ended during a game.
			uwp_telemetry::init(g_local_dir);

			uwp_frontend::init({g_local_dir, get_package_dir(), [](std::function<void()> func)
			{
				g_emu_callbacks.call_from_main_thread(std::move(func), nullptr);
			}, g_no_storage});

			// The app opens its controller menu; the XMB is started from the Games tab. A
			// LocalState/autoboot file (used by the remote test runs) boots straight away instead:
			// the XMB if it contains "xmb", an installed game if it holds a title ID (BLUS12345),
			// a game folder or .iso if it holds a path, otherwise the first program in LocalState/boot/.
			const std::string xmb_path = g_cfg_vfs.get_dev_flash() + "vsh/module/vsh.self";
			if (start_autotest())
			{
				// A batch test run (LocalState/autotest) boots its programs itself.
			}
			else if (fs::is_file(g_local_dir + "autoboot"))
			{
				fs::file f(g_local_dir + "autoboot");
				const std::string what = f ? fmt::trim(f.to_string(), " \t\r\n") : std::string();
				const std::string hdd0_game = g_cfg_vfs.get(g_cfg_vfs.dev_hdd0) + "game/" + what;
				std::string target;
				if (what == "xmb")
					target = xmb_path;
				else if (what.size() == 9 && fs::is_dir(hdd0_game))
					target = hdd0_game;
				else if (!what.empty() && fs::exists(what))
					target = what;
				else
					target = find_boot_target();
				// (LocalState/autoboot_back, test runs: started as by Game Vault, with this link as the way back)
				if (fs::file back{g_local_dir + "autoboot_back"})
					uwp_frontend::boot_from_link(target, fmt::trim(back.to_string(), " \t\r\n"), "");
				else if (!uwp_frontend::boot(target))
					g_state = shell_state::failed;
			}

			// Serve main-thread requests for as long as the app lives (shutdown needs them too).
			bool logged_end = false;
			for (u32 ticks = 1;; ticks++)
			{
				run_main_thread_queue();
				if (g_uwp_handoff || g_uwp_tm_dump)
				{
					// Hand-off timing: sample what the SPUs run every ~2 ms (Sleep(1) takes about that on the Xbox)
					for (u32 i = 0; i < 5; i++)
					{
						Sleep(1);
						if (g_uwp_handoff)
							uwp_chain_tick();
						if (g_uwp_tm_dump)
							uwp_tm_dump_tick();
					}
				}
				else
				{
					Sleep(10);
				}
				run_autotest();
				// Test runs: LocalState/spu_sample samples the SPU threads every tick and logs every 10 s
				if (g_uwp_spu_sample)
					uwp_spu_sample_tick(ticks % 1000 == 0);

				// Test runs: LocalState/handoff_stats (read every second below) times the waits between threads
				// (lv2.cpp); every 10 s it logs "UWP handoff" lines, and RSXThread.cpp logs "UWP hitch waits" lines.
				{
					static u64 s_handoff_at = 0;
					if (!g_uwp_handoff)
						s_handoff_at = 0;
					else if (const u64 now = get_system_time(); !s_handoff_at)
						s_handoff_at = now;
					else if (now - s_handoff_at >= 10'000'000)
					{
						uwp_handoff_report((now - s_handoff_at) / 1e6);
						s_handoff_at = now;
					}
				}

				// Test runs (not for release): an empty LocalState/stop_now ends the running game, so a remote A/B run
				// can start the next game from Game Vault without the pause menu (Device Portal can't stop RPCS3).
				// Test runs: an empty LocalState/exit_now closes the app (settings read at start, such as storage, take effect next launch)
				// Test runs: LocalState/usleep_host_under is read again every 100 ticks, so an A/B run can switch it
				// between games without closing the app (closing it froze the app on 12-11).
				if (ticks % 100 == 25)
				{
					g_uwp_spu_sample = fs::is_file(g_local_dir + "spu_sample");
					g_uwp_tm_dump = fs::is_file(g_local_dir + "tm_dump");
					if (uwp_pgo_dump_fn && fs::remove_file(g_local_dir + "pgo_dump"))
					{
						uwp_pgo_dump_fn((g_local_dir + "rpcs3.profraw").c_str());
						sys_log.success("UWP: training profile written");
					}
					uwp_vkrec_stress = fs::is_file(g_local_dir + "vk_stress2") ? 2 : fs::is_file(g_local_dir + "vk_stress1") ? 1 : 0;
					{
						// LocalState/vkrec_sync: a number, see vkrec.cpp
						fs::file sy{g_local_dir + "vkrec_sync"};
						const int sync = sy ? std::atoi(sy.to_string().c_str()) : 0;
						if (sync != uwp_vkrec_sync)
							sys_log.always()("UWP: vkrec_sync %d", sync);
						uwp_vkrec_sync = sync;
					}
					vk::g_uwp_cb_ring_long = fs::is_file(g_local_dir + "cb_ring_long"); // the old ring of 512 command buffers (A/B)
					// Live A/B of the visibility query settings: LocalState/zcull holds "r" (relaxed) and/or "s" (stats not accurate), or "-"
					if (fs::file zc{g_local_dir + "zcull"})
					{
						const std::string v = zc.to_string();
						g_cfg.video.relaxed_zcull_sync.set(v.find('r') != umax);
						g_cfg.video.precise_zpass_count.set(v.find('s') == umax);
					}
					rsx::g_uwp_fifo_plain = !fs::is_file(g_local_dir + "fifo_plain_off");
					g_uwp_mirror_writes = !fs::is_file(g_local_dir + "mirror_writes_off");
					g_uwp_spu_own_line = !fs::is_file(g_local_dir + "spu_own_line_off");
					g_uwp_tex_keep = !fs::is_file(g_local_dir + "tex_keep_off");
					uwp_vkrec_want = !fs::is_file(g_local_dir + "vk_thread_off"); // on by default since 12-31 (19-21 instead of 14-16 fps in inFamous)
					// LocalState/cpu_place: which threads get a physical core of their own (uwp_chain.cpp); read live
					{
						fs::file cp{g_local_dir + "cpu_place"};
						const std::string v = cp ? cp.to_string() : std::string();
						uwp_cpu_place_tick(v.find('2') != umax ? 2 : v.find('1') != umax ? 1 : 0);
					}
					// LocalState/host_prof: where the host CPU goes inside the SPU/PPU/RSX threads (uwp_chain.cpp), every 10 s
					{
						static u32 s_prof_secs = 0;
						const bool prof = fs::is_file(g_local_dir + "host_prof");
						uwp_host_prof_tick(prof);
						if (prof && ++s_prof_secs % 10 == 0)
							uwp_host_prof_report();
					}
					if (g_uwp_pso_times)
					{
						if (const std::string lines = uwp_d3d12_pso_lines(); !lines.empty())
							sys_log.always()("UWP PSO times (wall/CPU us):%s", lines);
					}
					if (const bool hs = fs::is_file(g_local_dir + "handoff_stats"); hs != g_uwp_handoff)
					{
						g_uwp_handoff = hs;
						sys_log.always()("UWP: hand-off timing (LocalState/handoff_stats) %s", hs ? "on" : "off");
					}
					g_uwp_spu_sites = g_uwp_spu_sample;
					fs::file f{g_local_dir + "usleep_host_under"};
					const bool manual = !!f;
					const u64 v = manual ? std::min<u64>(std::strtoull(f.to_string().c_str(), nullptr, 10), 100000) : g_uwp_usleep_host_under;
					if (manual != !g_uwp_usleep_auto || (manual && v != g_uwp_usleep_host_under))
					{
						g_uwp_usleep_auto = !manual;
						if (manual)
							g_uwp_usleep_host_under = v;
						sys_log.always()("UWP: guest usleeps now %s", manual ? fmt::format("manual: under %u us wait", v) : std::string("auto"));
					}
					g_uwp_gpu_prof = fs::is_file(g_local_dir + "gpu_prof");
					// Test runs: LocalState/code_look with "address size" (hex, a pair per line) prints that guest memory once
					if (fs::file look{g_local_dir + "code_look"}; look && Emu.IsRunning())
					{
						const std::string text = look.to_string();
						look.close();
						fs::remove_file(g_local_dir + "code_look");
						for (const std::string& line : fmt::split(text, {"\n", "\r"}))
						{
							u32 at = 0, size = 0;
							if (std::sscanf(line.c_str(), "%x %x", &at, &size) != 2)
								continue;
							for (u32 end = at + std::min<u32>(size, 0x10000); at < end;)
							{
								std::string out;
								for (const u32 from = at; at < end && at < from + 256; at += 4)
									fmt::append(out, " %08x", vm::check_addr(at, vm::page_readable, 4) ? u32{vm::_ref<be_t<u32>>(at)} : 0u);
								sys_log.always()("UWP look 0x%x:%s", (at - 1) & ~255u, out);
							}
						}
					}
					rsx::g_uwp_fifo_get_ahead = fs::is_file(g_local_dir + "fifo_get_ahead");
					g_uwp_user_cmd_shared = fs::is_file(g_local_dir + "user_cmd_shared");
					g_uwp_user_cmd_test = fs::is_file(g_local_dir + "user_cmd_test");
					vk::g_uwp_flush_spin = fs::is_file(g_local_dir + "flush_spin");
					vk::g_uwp_tight_copies = fs::is_file(g_local_dir + "tight_copies");
					vk::g_uwp_tex_pad = !fs::is_file(g_local_dir + "tex_upload_old");
					if (static bool s_tex_log = false; s_tex_log != fs::is_file(g_local_dir + "tex_log"))
						s_tex_log = !s_tex_log, rsx::g_uwp_tex_log = s_tex_log ? 400 : 0;
					if (fs::file f{g_local_dir + "tex_deswizzle_min"})
						vk::g_uwp_tex_gpu_deswizzle_min = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
					rsx::g_uwp_idle_reports = !fs::is_file(g_local_dir + "idle_reports_off");
					// LocalState/spin_yield: waits for guest memory give up their core (vm.cpp); no file = the default
					{
						static const u32 s_default = g_uwp_spin_yield;
						fs::file yf{g_local_dir + "spin_yield"};
						const u32 yv = yf ? static_cast<u32>(std::strtoul(yf.to_string().c_str(), nullptr, 10)) : s_default;
						if (yv != g_uwp_spin_yield)
						{
							g_uwp_spin_yield = yv;
							sys_log.always()("UWP: memory waits give up their core: %u (so far %u yields, %u sleeps)", yv, +g_uwp_spin_yields, +g_uwp_spin_sleeps);
						}
					}
					// LocalState/spu_penalty_us: the SPU delay penalty wait in us (SPUThread.cpp); no file = the default.
					{
						fs::file pf{g_local_dir + "spu_penalty_us"};
						const u64 pv = pf ? std::min<u64>(std::strtoull(pf.to_string().c_str(), nullptr, 10), 100000) : g_uwp_spu_penalty_default_us;
						if (pv != g_uwp_spu_penalty_us)
						{
							g_uwp_spu_penalty_us = pv;
							sys_log.always()("UWP: SPU delay penalty wait now %s", pv == umax ? std::string("RPCS3's (ms sleeps)") : fmt::format("%u us", pv));
						}
					}
					fs::file y{g_local_dir + "usleep_yield_under"};
					const u64 yv = y ? std::min<u64>(std::strtoull(y.to_string().c_str(), nullptr, 10), 100000) : 0;
					if (yv != g_uwp_usleep_yield_under)
					{
						g_uwp_usleep_yield_under = yv;
						sys_log.always()("UWP: guest usleeps under %u us now yield once and return", yv);
					}
				}
				if (ticks % 100 == 50 && fs::is_file(g_local_dir + "exit_now"))
				{
					fs::remove_file(g_local_dir + "exit_now");
					sys_log.always()("UWP: exit_now: closing the app");
					// No game shutdown first: a stopped game goes back to Game Vault, the Xbox then suspends this app in the
					// background before it can close itself, and the suspended app blocks every later launch (0x8027025A).
					// Seen 12-11 on both consoles. Caches are written as they grow; the log is flushed here.
					logs::listener::sync_all();
					TerminateProcess(GetCurrentProcess(), 0);
				}

				if (ticks % 100 == 0 && fs::is_file(g_local_dir + "stop_now"))
				{
					fs::remove_file(g_local_dir + "stop_now");
					if (!Emu.IsStopped(true))
					{
						sys_log.always()("UWP: stop_now: ending the running game");
						Emu.GracefulShutdown(false, true);
					}
				}

				if (g_state == shell_state::booting || g_state == shell_state::running)
				{
					watch_app_memory(ticks);
					gv_report_tick(ticks);
					start_background_precompile(ticks);
					report_stall(ticks);
				}
				else if (!logged_end && Emu.IsStopped(true))
				{
					log_app_memory("end");
					logged_end = true;
				}
			}
		}

		log_app_memory("end");
		return 0;
	}

	// Batch test runs for stress tests and benchmarks. LocalState/autotest names a folder of PS3
	// programs (.elf/.self; SPU images .spu.elf are skipped), or holds "bench" for the ones the
	// package ships in test/stress/ (uwp/bench and ps3autotests). They boot one
	// after another; each runs until it exits or for at most 300 s (or the seconds on the file's
	// second line). Their TTY output (and an output.txt they write next to themselves) and run time
	// go to LocalState/autotest_results.txt. The file is renamed to autotest.done before the first
	// boot, so a batch that is cut off never starts again when the app is next opened.
	struct autotest_batch
	{
		std::vector<std::string> programs;
		usz next = 0;
		bool running = false;
		bool timed_out = false;
		u32 limit_s = 300;
		u64 tty_start = 0;
		std::chrono::steady_clock::time_point started;
		std::chrono::steady_clock::time_point batch_started;
	};

	autotest_batch* g_autotest = nullptr;

	void autotest_write(const std::string& text)
	{
		fs::file f(g_local_dir + "autotest_results.txt", fs::write + fs::create + fs::append);
		if (f)
			f.write(text);
	}

	bool start_autotest()
	{
		if (!fs::is_file(g_local_dir + "autotest"))
			return false;

		const std::string spec = fs::file(g_local_dir + "autotest").to_string();
		fs::rename(g_local_dir + "autotest", g_local_dir + "autotest.done", true);

		const auto lines = fmt::split(spec, {"\n", "\r"});
		std::string what = lines.empty() ? std::string() : fmt::trim(lines[0], " \t");
		auto batch = std::make_unique<autotest_batch>();
		if (lines.size() > 1)
			batch->limit_s = std::clamp<u32>(static_cast<u32>(std::strtoul(lines[1].c_str(), nullptr, 10)), 5, 3600);

		// Lines after the second are a config override (YAML, as in config.yml) for every program,
		// e.g. "Core:" and "  Preferred SPU Threads: 4": written as <program>.yml, RPCS3's custom
		// config next to an ELF. A/B runs of a setting need no app change.
		std::string config;
		for (usz i = 0, nl = 0; i < spec.size(); i++)
		{
			if (spec[i] == '\n' && ++nl == 2)
			{
				config = spec.substr(i + 1);
				break;
			}
		}
		if (config.find_first_not_of(" \t\r\n") == umax)
			config.clear();

		// "benchonly": only bench.elf (quick A/B runs).
		std::string dir = what == "bench" || what == "benchonly" || what.empty() ? get_package_dir() + "test/stress/" : what;
		if (!dir.ends_with('/') && !dir.ends_with('\\'))
			dir += '/';

		// The package is read-only and some tests write output.txt next to themselves: run copies.
		if (dir.starts_with(get_package_dir()))
		{
			const std::string copy = g_local_dir + "autotest_programs/";
			fs::remove_all(copy, false);
			std::vector<std::string> sub{""};
			for (usz i = 0; i < sub.size(); i++)
			{
				fs::create_path(copy + sub[i]);
				for (const auto& entry : fs::dir(dir + sub[i]))
				{
					if (entry.name == "." || entry.name == "..")
						continue;
					if (entry.is_directory)
						sub.push_back(sub[i] + entry.name + '/');
					else
						fs::copy_file(dir + sub[i] + entry.name, copy + sub[i] + entry.name, true);
				}
			}
			dir = copy;
		}

		// Folders are walked one level deep (ps3autotests keeps one test per folder).
		std::vector<std::string> dirs{dir};
		for (usz i = 0; i < dirs.size(); i++)
		{
			for (const auto& entry : fs::dir(dirs[i]))
			{
				if (entry.name == "." || entry.name == "..")
					continue;
				if (entry.is_directory)
				{
					if (i == 0)
						dirs.push_back(dirs[i] + entry.name + '/');
				}
				else if ((entry.name.ends_with(".elf") || entry.name.ends_with(".self")) && !entry.name.ends_with(".spu.elf"))
				{
					batch->programs.push_back(dirs[i] + entry.name);
				}
			}
		}
		std::sort(batch->programs.begin(), batch->programs.end());
		if (what == "benchonly")
			std::erase_if(batch->programs, [](const std::string& p) { return !p.ends_with("/bench.elf"); });
		for (const auto& prog : batch->programs)
		{
			if (!config.empty())
				fs::write_file(prog + ".yml", fs::rewrite, config);
			else if (prog.starts_with(g_local_dir))
				fs::remove_file(prog + ".yml");
		}

		fs::remove_file(g_local_dir + "autotest_results.txt");
		autotest_write(fmt::format("AUTOTEST %s: %u programs, %u s limit each, PPU %s, SPU %s, usleep spin %u us\n", dir, batch->programs.size(), batch->limit_s,
			g_cfg.core.ppu_decoder.get(), g_cfg.core.spu_decoder.get(), g_uwp_usleep_spin_us));
		if (!config.empty())
			autotest_write(fmt::format("CONFIG\n%s%sEND CONFIG\n", config, config.ends_with('\n') ? "" : "\n"));
		sys_log.always()("UWP autotest: %u programs from %s", batch->programs.size(), dir);
		batch->batch_started = std::chrono::steady_clock::now();
		g_autotest = batch.release();
		return true;
	}

	void run_autotest()
	{
		autotest_batch* b = g_autotest;
		if (!b)
			return;

		const auto now = std::chrono::steady_clock::now();
		const std::string tty_path = fs::get_log_dir() + "TTY.log";

		if (b->running)
		{
			if (!Emu.IsStopped(true))
			{
				if (!b->timed_out && now - b->started > std::chrono::seconds(b->limit_s))
				{
					b->timed_out = true;
					sys_log.always()("UWP autotest: time limit reached, stopping");
					Emu.GracefulShutdown(false, true);
				}
				return;
			}

			const std::string& path = b->programs[b->next];
			const double secs = std::chrono::duration<double>(now - b->started).count();
			logs::listener::sync_all();
			std::string out;
			if (fs::file tty{tty_path}; tty && tty.size() > b->tty_start)
			{
				out.resize(tty.size() - b->tty_start);
				out.resize(tty.read_at(b->tty_start, out.data(), out.size()));
			}
			const std::string output_txt = path.substr(0, path.find_last_of("/\\") + 1) + "output.txt";
			if (fs::file f{output_txt})
			{
				out += "--- output.txt ---\n" + f.to_string();
				f.close();
				fs::remove_file(output_txt);
			}
			if (!out.empty() && !out.ends_with('\n'))
				out += '\n';
			const char* how = b->timed_out ? "timeout" : g_state == shell_state::failed ? "failed" : "ok";
			autotest_write(fmt::format("%sEND %s %s %.3fs\n", out, path, how, secs));
			sys_log.always()("UWP autotest: %s %s after %.3fs", path, how, secs);
			b->running = false;
			b->next++;
			return;
		}

		if (b->next >= b->programs.size())
		{
			const double secs = std::chrono::duration<double>(now - b->batch_started).count();
			autotest_write(fmt::format("AUTOTEST done in %.1fs\n", secs));
			sys_log.always()("UWP autotest: done");
			g_autotest = nullptr;
			delete b;
			return;
		}

		if (!Emu.IsStopped(true))
			return;

		const std::string& path = b->programs[b->next];
		b->tty_start = fs::file(tty_path).size();
		b->timed_out = false;
		b->started = now;
		autotest_write(fmt::format("RUN %s\n", path));
		g_state = shell_state::booting;
		if (!uwp_frontend::boot(path))
		{
			autotest_write(fmt::format("END %s boot-failed 0s\n", path));
			b->next++;
			return;
		}
		b->running = true;
	}

	// With LLVM precompilation off, XMB modules compile the first time they load: the XMB freezes for
	// 2-12 s per plugin (telemetry, 0.1.35.0: up to 5 min of frozen XMB in a first session after an
	// update). Once the XMB has drawn frames for 30 s, compile the rest of dev_flash in the background
	// at low priority (cached modules are skipped), so later visits hit the cache. One worker on one
	// JIT core. The XMB's plugins go first, then the libraries it loads. A finished run is remembered
	// in LocalState/background_compile_done (app version, firmware, cache folder), so it runs once per
	// update. LocalState/no_background_compile turns it off (0.1.31.4's version with every core
	// starved the XMB; this one has been one worker since 0.1.32.1).
	void start_background_precompile(u32 ticks)
	{
		static u32 since = 0;
		static u64 serial0 = 0;
		static bool started = false;

		if (Emu.IsStopped(true))
		{
			since = 0;
			started = false;
			return;
		}

		if (started || g_state != shell_state::running || !Emu.IsVsh() || g_cfg.core.ppu_decoder != ppu_decoder_type::llvm || g_cfg.core.llvm_precompilation)
			return;

		u64 serial;
		{
			std::lock_guard lock(g_frame_mutex);
			serial = g_frame_serial;
		}

		if (!since)
		{
			since = ticks;
			serial0 = serial;
			return;
		}

		if (ticks - since < 3000 || serial == serial0)
			return;

		started = true;
		if (fs::is_file(g_local_dir + "no_background_compile"))
			return;

		const std::string done_path = g_local_dir + "background_compile_done";
		std::string stamp = fmt::format("%s|%s|%s", RPCS3_XBOX_VERSION, utils::get_firmware_version(), fs::get_cache_dir());
		if (fs::file f{done_path}; f && f.to_string() == stamp)
			return;

		sys_log.always()("UWP: compiling the remaining dev_flash PPU modules in the background");
		g_fxo->init<named_thread>("PPU Background Compiler"sv, [done_path, stamp = std::move(stamp)]()
		{
			thread_ctrl::scoped_priority low_prio(-1);
			// Libraries only: precompiling executables swaps out the running XMB's main module.
			g_ppu_precompile_prx_only = true;
			const u64 start = get_system_time();
			for (const char* dir : {"/dev_flash/vsh/module/", "/dev_flash/sys/internal/", "/dev_flash/sys/external/"})
			{
				if (Emu.IsStopped())
					break;
				std::vector<std::string> dirs{vfs::get(dir)};
				const u64 dir_start = get_system_time();
				ppu_precompile(dirs, nullptr, false);
				sys_log.notice("UWP: background PPU compile of %s took %us", dir, (get_system_time() - dir_start) / 1'000'000);
			}
			const bool stopped = Emu.IsStopped();
			if (!stopped)
				fs::write_file(done_path, fs::rewrite, stamp);
			sys_log.always()("UWP: background PPU compile %s after %us", stopped ? "stopped" : "finished", (get_system_time() - start) / 1'000'000);
		});
	}

	// Startup stall diagnosis: while emulation runs and no new frame arrived for a second, log
	// once a second (up to 20 times per stall) where each PPU thread is.
	void report_stall(u32 ticks)
	{
		static u64 last_serial = 0;
		static u32 last_change = 0;
		static u32 reports = 0;

		if (Emu.IsStopped(true) || !Emu.IsRunning())
		{
			last_change = ticks;
			reports = 0;
			return;
		}

		u64 serial;
		{
			std::lock_guard lock(g_frame_mutex);
			serial = g_frame_serial;
		}

		// Spartan: short stalls (the J-Stars stutter: 60-300 ms frames with RSX idle, nothing logged). Once per stall,
		// 80 ms in, each PPU thread's function (running or waiting) and the running SPU count are tallied; the tally
		// goes to the log every 10 s, so the game function the frame waits on shows up without logging every stall.
		static u64 s_frame_at = 0;
		static bool s_sampled = false;
		static std::map<std::string, u32> s_tally;
		static u32 s_stalls = 0;
		static u64 s_tally_at = 0;
		// Host CPU time per PPU/SPU thread id at the last new frame, and the sums over the sampled stalls.
		static std::unordered_map<u32, u64> s_cpu_at_frame;
		static u64 s_cpu_main_us = 0, s_cpu_ppu_us = 0, s_cpu_spu_us = 0, s_cpu_span_us = 0;
		const u64 now_us = get_system_time();
		if (!s_tally_at)
			s_tally_at = now_us;
		if (now_us - s_tally_at >= 10'000'000)
		{
			if (s_stalls)
			{
				// Every entry, the ones that answer "what holds the frame" first: the main thread, threads running
				// at the sample and the running SPU count; then the rest by count. (A cap of 14 cut exactly these.)
				std::vector<std::tuple<int, u32, std::string>> top;
				for (const auto& [k, n] : s_tally)
				{
					const bool key = k.find("main_thread") != umax || k.find("(RUN)") != umax || k.find("(SLOT)") != umax || k.find("(Q)") != umax || k.starts_with("SPUs running");
					top.emplace_back(key ? 0 : 1, n, k);
				}
				std::sort(top.begin(), top.end(), [](const auto& a, const auto& b)
				{
					if (std::get<0>(a) != std::get<0>(b))
						return std::get<0>(a) < std::get<0>(b);
					if (std::get<1>(a) != std::get<1>(b))
						return std::get<1>(a) > std::get<1>(b);
					return std::get<2>(a) < std::get<2>(b);
				});
				std::string text;
				for (usz i = 0; i < top.size(); i++)
					fmt::append(text, "%s %s x%u", i ? ";" : "", std::get<2>(top[i]), std::get<1>(top[i]));
				sys_log.notice("UWP short stalls: %u in 10 s (sampled 80 ms in):%s", s_stalls, text);
				// Per stall, from the last frame to the sample: CPU time the game's threads got. Main thread near the
				// span = it computes; near 0 while not blocked = no core for it; all threads near 8x span = Xbox full.
				const f64 n = s_stalls;
				sys_log.notice("UWP short stalls CPU: per stall %.0f ms since the last frame: main thread %.0f ms, all PPU threads %.0f ms, all SPU threads %.0f ms (%.1f host threads busy)",
					s_cpu_span_us / n / 1000., s_cpu_main_us / n / 1000., s_cpu_ppu_us / n / 1000., s_cpu_spu_us / n / 1000.,
					s_cpu_span_us ? static_cast<f64>(s_cpu_ppu_us + s_cpu_spu_us) / s_cpu_span_us : 0.);
			}
			s_tally.clear(), s_stalls = 0, s_tally_at = now_us;
			s_cpu_main_us = s_cpu_ppu_us = s_cpu_spu_us = s_cpu_span_us = 0;
		}

		if (serial != last_serial || !last_change)
		{
			if (reports)
				sys_log.always()("UWP stall: frames resumed after %.2fs", (ticks - last_change) / 100.0);
			last_serial = serial;
			last_change = ticks;
			reports = 0;

			// The game's file was not copied completely: say so once its first pictures are there (it may run for hours
			// before it needs the missing part, or never start)
			if (serial > 30 && g_uwp_iso_missing)
			{
				const u64 missing = g_uwp_iso_missing.exchange(0);
				rsx::overlays::queue_message(fmt::format("This game file is not complete: %.1f GB is missing at the end. The game may stop or freeze. Copy it to your drive again.",
					std::max(missing / 1e9, 0.1)), 20'000'000);
			}

			s_frame_at = now_us, s_sampled = false;
			s_cpu_at_frame.clear();
			idm::select<named_thread<ppu_thread>>([&](u32 id, named_thread<ppu_thread>& ppu) { s_cpu_at_frame[id] = thread_ctrl::get_cpu_time_us(ppu); });
			idm::select<named_thread<spu_thread>>([&](u32 id, named_thread<spu_thread>& spu) { s_cpu_at_frame[id] = thread_ctrl::get_cpu_time_us(spu); });
			return;
		}

		if (!s_sampled && s_frame_at && now_us - s_frame_at >= 80'000)
		{
			s_sampled = true;
			s_stalls++;
			u32 spu_running = 0;
			// The guest scheduler lets only g_cfg.core.ppu_threads (2) PPU threads run at once; the other ready ones
			// wait for a slot (LV2 suspended). Tag: SLOT = holds one, Q = ready but waiting for one, w = blocked.
			// CPU = host CPU time each thread got since the last frame: tells "computing" from "waiting" from
			// "runnable but the Xbox gave it no core".
			// The slot pointers are taken under the scheduler lock and then only compared (never dereferenced), so
			// the idm walk below does not nest inside lv2_obj::g_mutex.
			const ppu_thread* slot0 = nullptr;
			const ppu_thread* slot1 = nullptr;
			{
				reader_lock lock(lv2_obj::g_mutex);
				slot0 = lv2_obj::get_running_ppu(0);
				slot1 = lv2_obj::get_running_ppu(1);
			}
			idm::select<named_thread<ppu_thread>>([&](u32 id, named_thread<ppu_thread>& ppu)
			{
				const char* func = ppu.current_function ? ppu.current_function : ppu.last_function;
				const auto st = +ppu.state;
				const ppu_thread* self = &ppu;
				const char* tag = self == slot0 || self == slot1 ? "SLOT" : ppu.ack_suspend && (st & cpu_flag::suspend) ? "Q" : st & cpu_flag::wait ? "w" : "RUN";
				const std::string name = ppu.get_name();
				s_tally[fmt::format("%s:%s(%s)", name, func ? func : "-", tag)]++;
				const u64 c = thread_ctrl::get_cpu_time_us(ppu);
				const auto it = s_cpu_at_frame.find(id);
				const u64 d = it != s_cpu_at_frame.end() && c >= it->second ? c - it->second : 0;
				s_cpu_ppu_us += d;
				if (name.ends_with("main_thread"))
					s_cpu_main_us += d;
			});
			idm::select<named_thread<spu_thread>>([&](u32 id, named_thread<spu_thread>& spu)
			{
				spu_running += !(spu.state & cpu_flag::wait);
				const u64 c = thread_ctrl::get_cpu_time_us(spu);
				const auto it = s_cpu_at_frame.find(id);
				s_cpu_spu_us += it != s_cpu_at_frame.end() && c >= it->second ? c - it->second : 0;
			});
			s_cpu_span_us += now_us - s_frame_at;
			s_tally[fmt::format("SPUs running %u", spu_running)]++;
		}

		const u32 idle = ticks - last_change;
		// Every second for 20 s, then every 30 s for 10 more minutes (All-Stars stayed frozen for 5 minutes and the
		// reports had stopped at 20 s)
		if (idle < 100 || idle % 100 != 0 || (reports >= 20 && (idle % 3000 != 0 || reports >= 40)))
			return;

		reports++;
		u32 loops_shown = 0;
		// In pieces: Game Vault keeps the first 2 KB of a log line, so players' logs lost everything after thread 17
		std::string out;
		const auto flush = [&out](usz limit)
		{
			if (out.size() > limit)
			{
				sys_log.always()("UWP stall:%s", out);
				out.clear();
			}
		};
		sys_log.always()("UWP stall: no new frame for %.0fs (frame %u):", idle / 100.0, serial);
		if (const auto render = rsx::get_current_renderer(); render && render->ctrl)
		{
			fmt::append(out, "\n  RSX: get=0x%x put=0x%x ref=0x%x last semaphore 0x%x (cmd at 0x%x)", +render->ctrl->get, +render->ctrl->put, +render->ctrl->ref,
				render->last_sema_addr, render->last_sema_cmd);
			fmt::append(out, "\n  RSX: %s", rsx::uwp_rsx_stall_text(render));
			int state[8]{};
			uint64_t age[8]{}, took[8]{};
			const int n = uwp_vkrec_submits(state, age, took, 8);
			fmt::append(out, "\n  last submits, newest first (chip: 0 done, 1 not done, -1 unknown):");
			for (int i = 0; i < n; i++)
				fmt::append(out, " [%d, %.1f ms ago, %s]", state[i], age[i] / 1000., took[i] ? fmt::format("took %.2f ms", took[i] / 1000.) : std::string("STILL IN THE DRIVER"));
		}
		flush(0);
		idm::select<named_thread<ppu_thread>>([&](u32, ppu_thread& ppu)
		{
			const char* func = ppu.current_function;
			fmt::append(out, "\n  %s: cia=0x%x state=%s func=%s last=%s", ppu.get_name(), ppu.cia, +ppu.state,
				func ? func : "-", ppu.last_function ? ppu.last_function : "-");
			flush(1500);

			// Threads that look at something over and over, with a sleep in between or without (Naughty Dog games): at what? Their registers, callers
			// and the code around, in the 2nd report of a stall (three threads at most, a line each)
			if (reports != 2 || (func ? std::strcmp(func, "sys_timer_usleep") != 0 : !!(ppu.state & cpu_flag::wait)) || loops_shown >= 3 || !vm::check_addr(ppu.cia, vm::page_readable, 4))
				return;
			loops_shown++;
			flush(0);
			fmt::append(out, "\n  loop of %s: lr=0x%x", ppu.get_name(), ppu.lr);
			for (u32 i : {1, 3, 4, 5, 6, 7, 8, 9, 10, 11, 0, 24, 25, 26, 27, 28, 29, 30, 31})
				fmt::append(out, " r%u=0x%x", i, ppu.gpr[i]);
			out += "\n  callers:";
			for (u32 sp = static_cast<u32>(ppu.gpr[1]), n = 0; n < 8 && vm::check_addr(sp, vm::page_readable, 32); n++)
			{
				const u32 next = vm::_ref<be_t<u32>>(sp + 4);
				if (next <= sp || !vm::check_addr(next, vm::page_readable, 32))
					break;
				fmt::append(out, " 0x%x", u32{vm::_ref<be_t<u32>>(next + 20)});
				sp = next;
			}
			const u32 from = ppu.cia - 320;
			fmt::append(out, "\n  code from 0x%x:", from);
			for (u32 a = from; a < from + 480 && vm::check_addr(a, vm::page_readable, 4); a += 4)
				fmt::append(out, " %08x", u32{vm::_ref<be_t<u32>>(a)});
			flush(0);

			// What its registers point at (32 bytes each): the value it waits for is most likely one of them
			out += "\n  memory at registers:";
			for (u32 i = 3, n = 0; i < 32 && n < 16; i++)
			{
				const u32 at = static_cast<u32>(ppu.gpr[i]) & -4;
				if (i == 13 || at < 0x10000 || ppu.gpr[i] > u32{umax} || !vm::check_addr(at, vm::page_readable, 32))
					continue;
				n++;
				fmt::append(out, " r%u:", i);
				for (u32 a = at; a < at + 32; a += 4)
					fmt::append(out, "%s%08x", a == at ? "" : ".", u32{vm::_ref<be_t<u32>>(a)});
			}
			flush(0);
		});
		if (reports == 2)
		{
			fmt::append(out, "\n  %s", uwp_describe_jump_puts(60));
			flush(0);
		}
		u32 spu_loops_shown = 0;
		std::set<u32> spurs_shown;
		idm::select<named_thread<spu_thread>>([&](u32, spu_thread& spu)
		{
			// SPURS management areas (2nd report): ready counts, contention, workload state = is a job still waiting to be taken?
			if (reports == 2 && spu.spurs_addr && spu.spurs_addr != umax && vm::check_addr(spu.spurs_addr, vm::page_readable, 0x200) && spurs_shown.emplace(spu.spurs_addr).second)
			{
				flush(0);
				fmt::append(out, "\n  SPURS 0x%x:", spu.spurs_addr);
				for (u32 i = 0; i < 0x100; i += 4)
					fmt::append(out, "%s%08x", i % 16 ? "." : " ", u32{vm::_ref<be_t<u32>>(spu.spurs_addr + i)});
				flush(0);
			}
			fmt::append(out, "\n  %s: pc=0x%x state=%s", spu.get_name(), spu.pc, +spu.state);
			if (reports == 1 && g_cfg.core.mfc_debug && !spu.mfc_history.empty())
			{
				// Entries: command (pc in the high address), time, 128 bytes; the oldest one is at the index in the name
				fs::file(g_local_dir + fmt::format("mfc_%x_%u.bin", spu.lv2_id, spu.mfc_dump_idx % spu_thread::max_mfc_dump_idx), fs::rewrite)
					.write(spu.mfc_history.data(), spu.mfc_history.size() * sizeof(mfc_cmd_dump));
			}
			if (const u32 n = std::min<u32>(spu.mfc_size, 16))
			{
				fmt::append(out, " memory commands waiting (barrier 0x%x, fence 0x%x):", +spu.mfc_barrier, +spu.mfc_fence);
				for (u32 i = 0; i < n; i++)
					fmt::append(out, " [%x tag %u ls %x ea %x size %x]", +spu.mfc_queue[i].cmd, +spu.mfc_queue[i].tag, spu.mfc_queue[i].lsa, spu.mfc_queue[i].eal, spu.mfc_queue[i].size);
			}
			flush(1500);

			// An SPU that runs and runs (2nd report): its reservation, registers, code and the memory line it waits on
			if (reports != 2 || spu_loops_shown >= 2 || spu.state & cpu_flag::wait || spu.is_stopped())
				return;
			spu_loops_shown++;
			flush(0);
			{
				// Its way round: where it is and its last memory command, looked at for 30 ms
				std::map<std::string, u32> seen;
				for (u32 i = 0; i < 3000; i++)
				{
					seen[fmt::format("%x:%x@%x", spu.pc, +spu.ch_mfc_cmd.cmd, spu.ch_mfc_cmd.eal)]++;
					for (u64 t = get_system_time(); get_system_time() - t < 10;)
						_mm_pause();
				}
				std::vector<std::pair<u32, std::string>> top;
				for (auto& [k, v] : seen)
					top.emplace_back(v, k);
				std::sort(top.rbegin(), top.rend());
				fmt::append(out, "\n  way round of %s (pc:command@address):", spu.get_name());
				for (usz i = 0; i < top.size() && i < 70; i++)
					fmt::append(out, " %s x%u", top[i].second, top[i].first);
				flush(0);
				if (fs::is_file(g_local_dir + "spu_dump"))
					fs::file(g_local_dir + fmt::format("spu_ls_%x.bin", spu.id), fs::rewrite).write(spu.ls, SPU_LS_SIZE);
			}
			const u32 raddr = spu.raddr, last = spu.last_getllar, eal = spu.ch_mfc_cmd.eal & 0xffffff80;
			fmt::append(out, "\n  loop of %s: reservation 0x%x, last GETLLAR at pc 0x%x, last MFC command 0x%x lsa 0x%x ea 0x%x\n  registers:", spu.get_name(), raddr, last, +spu.ch_mfc_cmd.cmd, spu.ch_mfc_cmd.lsa, spu.ch_mfc_cmd.eal);
			for (u32 i = 0; i < 80; i++)
				fmt::append(out, " %u=%08x.%08x.%08x.%08x", i, spu.gpr[i]._u32[3], spu.gpr[i]._u32[2], spu.gpr[i]._u32[1], spu.gpr[i]._u32[0]);
			flush(0);
			const u32 from = std::max<u32>(spu.pc & ~3u, 0x200) - 0x200;
			fmt::append(out, "\n  code from 0x%x:", from);
			for (u32 a = from; a < from + 0x400 && a < SPU_LS_SIZE; a += 4)
				fmt::append(out, " %08x", u32{spu._ref<be_t<u32>>(a)});
			flush(0);
			for (u32 line : {raddr, eal})
			{
				if (!line || !vm::check_addr(line, vm::page_readable, 128))
					continue;
				fmt::append(out, "\n  memory 0x%x (reservation time 0x%x):", line, +vm::reservation_acquire(line));
				for (u32 a = line; a < line + 128; a += 4)
					fmt::append(out, " %08x", u32{vm::_ref<be_t<u32>>(a)});
			}
			flush(0);
		});
		flush(0);
	}

	// The newest frame from the emulator, uploaded into a texture of the shell's device; shared by the
	// XAML shell's render thread and the software-drawn menu's loop.
	struct game_frame
	{
		bool have_frame = false;
		bool frame_live = false; // a frame counts as live until it has gone a second without changing
		ID3D11Texture2D* texture = nullptr;
	};

	game_frame update_game_frame(ID3D11Device* dev, ID3D11DeviceContext* ctx, shell_state st, bool new_game = false)
	{
		static u64 shown_serial = 0;
		static ID3D11Texture2D* frame_tex = nullptr;
		static std::vector<u8> shown_pixels;
		bool have_frame = false, upload = false;
		if (st == shell_state::running || st == shell_state::booting)
		{
			std::lock_guard lock(g_frame_mutex);
			if (new_game)
			{
				// A new game: the last picture of the previous one must not show.
				g_frame_serial = 0;
				shown_serial = 0;
			}
			if (g_frame_serial && g_frame_width == c_display_width && g_frame_height == c_display_height)
			{
				if (!frame_tex)
				{
					D3D11_TEXTURE2D_DESC td{};
					td.Width = c_display_width;
					td.Height = c_display_height;
					td.MipLevels = 1;
					td.ArraySize = 1;
					td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
					td.SampleDesc.Count = 1;
					td.Usage = D3D11_USAGE_DEFAULT;
					dev->CreateTexture2D(&td, nullptr, &frame_tex);
				}
				if (frame_tex && shown_serial != g_frame_serial)
				{
					g_frame_pixels.swap(shown_pixels);
					shown_serial = g_frame_serial;
					upload = true;
				}
				have_frame = frame_tex != nullptr;
			}
		}
		if (upload)
			ctx->UpdateSubresource(frame_tex, 0, nullptr, shown_pixels.data(), c_display_width * 4, 0);

		static auto last_new_frame = std::chrono::steady_clock::now();
		if (upload)
			last_new_frame = std::chrono::steady_clock::now();
		return {have_frame, have_frame && std::chrono::steady_clock::now() - last_new_frame < std::chrono::seconds(1), frame_tex};
	}

	// While a game boots without a frame (first boots compile PPU code for minutes), or while
	// PPU/SPU code compiles and the last frame has stopped changing, show a loading screen with
	// the compile progress instead of a plain color or a frozen picture.
	bool show_loading_screen(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, shell_state st, bool have_frame, bool frame_live)
	{
		if (st != shell_state::booting && st != shell_state::running)
			return false;

		static bool showing = false;
		static auto since = std::chrono::steady_clock::now();
		static auto last_shown = std::chrono::steady_clock::now();
		static u32 tick = 0;

		// The module/file counters belong to the compile in progress; the progress text can
		// still hold an older message (e.g. the shader cache's "pipeline object N of N").
		const u32 total = g_progr_ptotal, done = g_progr_pdone;
		const u32 ftotal = g_progr_ftotal, fdone = g_progr_fdone;
		const bool compiling = (total && done < total) || (ftotal && fdone < ftotal);
		const std::string text = compiling ? std::string() : std::string(g_progr_text);

		// Over a picture, only when a compile has run 1.5 s (short on-demand compiles don't flash it).
		static bool was_compiling = false;
		static auto compile_since = std::chrono::steady_clock::now();
		if (compiling && !was_compiling)
			compile_since = std::chrono::steady_clock::now();
		was_compiling = compiling;
		const bool long_compile = compiling && std::chrono::steady_clock::now() - compile_since >= std::chrono::milliseconds(1500);

		if (frame_live || (have_frame && !long_compile) || (!compiling && (text.empty() || st == shell_state::running)))
		{
			showing = false;
			return false;
		}
		// The elapsed time covers the whole compile: a compile runs file by file and stage by
		// stage, with short gaps between them, so only restart it after 10 s without a screen.
		const auto now = std::chrono::steady_clock::now();
		if (!showing)
		{
			showing = true;
			if (now - last_shown > std::chrono::seconds(10))
				since = now;
			tick = 0;
		}
		last_shown = now;

		static ID3D11Texture2D* tex = nullptr;
		if (!tex)
		{
			D3D11_TEXTURE2D_DESC td{};
			td.Width = uwp_frontend::canvas_width;
			td.Height = uwp_frontend::canvas_height;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)))
				return false;
		}

		// Redraw a few times a second; the text and counters change slowly.
		if (tick++ % 15 == 0)
		{
			const u64 secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - since).count();
			std::string title = text, detail;
			if (compiling)
			{
				title = "Compiling PPU code";
				if (ftotal)
					fmt::append(detail, "File %u of %u", fdone, ftotal);
				if (total)
					fmt::append(detail, "%sModule %u of %u", ftotal ? ", " : "", done, total);
				detail += ". ";
			}
			fmt::append(detail, "%u:%02u elapsed.\n\nThe first start of a game or the system menu compiles its code for this console. "
				"Later starts reuse it.", secs / 60, secs % 60);
			const u32* pixels = nullptr;
			if (!uwp_frontend::loading_frame(title, detail, done, total, pixels))
				return false;
			ctx->UpdateSubresource(tex, 0, nullptr, pixels, uwp_frontend::canvas_width * 4, 0);
		}

		ID3D11Resource* target = nullptr;
		rtv->GetResource(&target);
		ctx->CopyResource(target, tex);
		target->Release();
		return true;
	}

	// The red error screen with the fatal log line that caused it, so a crash can be reported
	// without the log. False (plain red) when there is no text or the menu isn't ready.
	bool show_error_screen(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv)
	{
		static ID3D11Texture2D* tex = nullptr;
		static std::string shown;
		std::string text;
		{
			std::lock_guard lock(g_frame_mutex);
			text = g_fatal_text;
		}
		if (text.empty())
			return false;
		if (!tex)
		{
			D3D11_TEXTURE2D_DESC td{};
			td.Width = uwp_frontend::canvas_width;
			td.Height = uwp_frontend::canvas_height;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)))
				return false;
		}
		if (shown != text)
		{
			const u32* pixels = nullptr;
			if (!uwp_frontend::loading_frame("Emulation error", text + "\n\nThe full log is LocalState/rpcs3/RPCS3.log (RPCS3.prev.log after the app restarts).", 0, 0, pixels))
				return false;
			ctx->UpdateSubresource(tex, 0, nullptr, pixels, uwp_frontend::canvas_width * 4, 0);
			shown = text;
		}
		ID3D11Resource* target = nullptr;
		rtv->GetResource(&target);
		ctx->CopyResource(target, tex);
		target->Release();
		return true;
	}

	template <typename I>
	struct inspectable_impl : I
	{
		LONG refs = 1;
		const GUID& iid;

		explicit inspectable_impl(const GUID& id) : iid(id) {}
		virtual ~inspectable_impl() = default;

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
		{
			if (riid == __uuidof(IUnknown) || riid == __uuidof(IInspectable) || riid == iid)
			{
				*out = static_cast<I*>(this);
				this->AddRef();
				return S_OK;
			}
			*out = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const LONG r = InterlockedDecrement(&refs);
			if (!r)
				delete this;
			return r;
		}
		HRESULT STDMETHODCALLTYPE GetIids(ULONG* count, IID** iids) override
		{
			*count = 0;
			*iids = nullptr;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* name) override
		{
			*name = nullptr;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* level) override
		{
			*level = BaseTrust;
			return S_OK;
		}
	};

	struct view final : inspectable_impl<winrt_min::IFrameworkView>
	{
		winrt_min::ICoreWindow* window = nullptr;

		view() : inspectable_impl(winrt_min::IID_IFrameworkView) {}

		HRESULT STDMETHODCALLTYPE Initialize(IInspectable*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE SetWindow(winrt_min::ICoreWindow* w) override
		{
			window = w;
			window->AddRef();
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE Load(HSTRING) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE Uninitialize() override { return S_OK; }

		HRESULT STDMETHODCALLTYPE Run() override
		{
			window->Activate();
			uwp_input_attach_view();
			winrt_min::ICoreDispatcher* dispatcher = nullptr;
			window->get_Dispatcher(&dispatcher);

			// RPCS3 threads need large stacks; give the emulator its own thread.
			CloseHandle(CreateThread(nullptr, 16 * 1024 * 1024, emulator_thread, nullptr, 0, nullptr));

			ID3D11Device* dev = nullptr;
			ID3D11DeviceContext* ctx = nullptr;
			IDXGISwapChain1* sc = nullptr;
			ID3D11RenderTargetView* rtv = nullptr;
			const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			D3D_FEATURE_LEVEL got_fl{};
			const HRESULT hr_dev = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4, D3D11_SDK_VERSION, &dev, &got_fl, &ctx);
			sys_log.notice("UWP: D3D11CreateDevice: 0x%08x, feature level 0x%x", static_cast<u32>(hr_dev), static_cast<u32>(got_fl));
			if (SUCCEEDED(hr_dev))
			{
				IDXGIDevice* dxdev = nullptr;
				IDXGIAdapter* adapter = nullptr;
				IDXGIFactory2* factory = nullptr;
				dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxdev));
				dxdev->GetAdapter(&adapter);
				adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
				DXGI_SWAP_CHAIN_DESC1 desc{};
				desc.Width = 1920;
				desc.Height = 1080;
				desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
				desc.SampleDesc.Count = 1;
				desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
				desc.BufferCount = 2;
				desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
				desc.Scaling = DXGI_SCALING_STRETCH;
				const HRESULT hr_sc = factory->CreateSwapChainForCoreWindow(dev, reinterpret_cast<IUnknown*>(window), &desc, nullptr, &sc);
				sys_log.notice("UWP: CreateSwapChainForCoreWindow: 0x%08x", static_cast<u32>(hr_sc));
				if (SUCCEEDED(hr_sc))
				{
					ID3D11Texture2D* backbuffer = nullptr;
					sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuffer));
					dev->CreateRenderTargetView(backbuffer, nullptr, &rtv);
					backbuffer->Release();
				}
				factory->Release();
				adapter->Release();
				dxdev->Release();
			}

			for (;;)
			{
				dispatcher->ProcessEvents(3 /* CoreProcessEventsOption::ProcessAllIfPresent: don't wait for input */);
				if (!sc || !rtv)
				{
					Sleep(100);
					continue;
				}

				// The menu, whenever no game is booting or running.
				const u32* menu_pixels = nullptr;
				bool menu_changed = false;
				if (uwp_frontend::frame(window, menu_pixels, menu_changed))
				{
					static ID3D11Texture2D* menu_tex = nullptr;
					if (!menu_tex)
					{
						D3D11_TEXTURE2D_DESC td{};
						td.Width = uwp_frontend::canvas_width;
						td.Height = uwp_frontend::canvas_height;
						td.MipLevels = 1;
						td.ArraySize = 1;
						td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
						td.SampleDesc.Count = 1;
						td.Usage = D3D11_USAGE_DEFAULT;
						dev->CreateTexture2D(&td, nullptr, &menu_tex);
						menu_changed = true;
					}
					if (menu_tex)
					{
						if (menu_changed)
							ctx->UpdateSubresource(menu_tex, 0, nullptr, menu_pixels, uwp_frontend::canvas_width * 4, 0);
						ID3D11Resource* target = nullptr;
						rtv->GetResource(&target);
						ctx->CopyResource(target, menu_tex);
						target->Release();
					}
					sc->Present(1, 0);
					continue;
				}
				static const float blue[4] = {0.10f, 0.25f, 0.60f, 1}, green[4] = {0.10f, 0.55f, 0.20f, 1}, red[4] = {0.70f, 0.12f, 0.12f, 1};
				const shell_state st = g_state;

				// Show the emulator's latest frame while it runs; otherwise the status color.
				const game_frame game = update_game_frame(dev, ctx, st);
				ID3D11Texture2D* frame_tex = game.texture;
				const bool have_frame = game.have_frame, frame_live = game.frame_live;

				if (show_loading_screen(dev, ctx, rtv, st, have_frame, frame_live))
				{
					// Drawn by show_loading_screen.
				}
				else if (have_frame)
				{
					ID3D11Resource* target = nullptr;
					rtv->GetResource(&target);
					ctx->CopyResource(target, frame_tex);
					target->Release();
				}
				else if (st != shell_state::failed || !show_error_screen(dev, ctx, rtv))
				{
					ctx->ClearRenderTargetView(rtv, st == shell_state::failed ? red : st == shell_state::finished ? green : blue);
				}
				const HRESULT hr_present = sc->Present(1, 0);

				static u32 frames = 0;
				static shell_state last_logged = shell_state::booting;
				if (++frames == 1 || FAILED(hr_present) || st != last_logged)
				{
					sys_log.notice("UWP: frame %u, state %u, Present: 0x%08x", frames, static_cast<u32>(st), static_cast<u32>(hr_present));
					last_logged = st;
				}
			}
			return S_OK;
		}
	};

	struct view_source final : inspectable_impl<winrt_min::IFrameworkViewSource>
	{
		view_source() : inspectable_impl(winrt_min::IID_IFrameworkViewSource) {}

		HRESULT STDMETHODCALLTYPE CreateView(winrt_min::IFrameworkView** out) override
		{
			*out = new view();
			return S_OK;
		}
	};

	// ---- XAML shell ----
	// The menu, the boot / error screens and the pause menu are XAML (uwp_xaml.cpp). This is the part that
	// stays here: the D3D11 device and composition swap chain behind the XAML game panel, the render thread
	// that presents the emulator's frames into it, and the state the XAML shell shows its overlays for.

	struct xaml_gfx
	{
		ID3D11Device* dev = nullptr;
		ID3D11DeviceContext* ctx = nullptr;
		IDXGISwapChain1* sc = nullptr;
		ID3D11RenderTargetView* rtv = nullptr;
	} g_xaml_gfx;

	// Written by the render thread, read by the XAML shell's tick.
	atomic_t<bool> g_xaml_have_frame{false}, g_xaml_frame_live{false};

	// A game that was started from the menu counts as booting until the emulator reports that it runs.
	shell_state effective_state()
	{
		const shell_state st = g_state;
		return st == shell_state::finished && uwp_frontend::in_game() ? shell_state::booting : st;
	}

	// UI thread: the swap chain the XAML game panel shows. The caller releases its reference.
	IDXGISwapChain1* create_xaml_swap_chain()
	{
		xaml_gfx& g = g_xaml_gfx;
		const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
		D3D_FEATURE_LEVEL got_fl{};
		const HRESULT hr_dev = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4, D3D11_SDK_VERSION, &g.dev, &got_fl, &g.ctx);
		sys_log.notice("UWP: D3D11CreateDevice: 0x%08x, feature level 0x%x", static_cast<u32>(hr_dev), static_cast<u32>(got_fl));
		if (FAILED(hr_dev))
			return nullptr;

		IDXGIDevice* dxdev = nullptr;
		IDXGIAdapter* adapter = nullptr;
		IDXGIFactory2* factory = nullptr;
		g.dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxdev));
		dxdev->GetAdapter(&adapter);
		adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
		DXGI_SWAP_CHAIN_DESC1 desc{};
		desc.Width = c_display_width;
		desc.Height = c_display_height;
		desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.BufferCount = 2;
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		desc.Scaling = DXGI_SCALING_STRETCH;
		desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
		const HRESULT hr_sc = factory->CreateSwapChainForComposition(g.dev, &desc, nullptr, &g.sc);
		sys_log.notice("UWP: CreateSwapChainForComposition: 0x%08x", static_cast<u32>(hr_sc));
		if (SUCCEEDED(hr_sc))
		{
			ID3D11Texture2D* backbuffer = nullptr;
			g.sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuffer));
			g.dev->CreateRenderTargetView(backbuffer, nullptr, &g.rtv);
			backbuffer->Release();
			g.sc->AddRef();
		}
		factory->Release();
		adapter->Release();
		dxdev->Release();
		return SUCCEEDED(hr_sc) ? g.sc : nullptr;
	}

	// Presents the emulator's frames into the XAML game panel while a game boots or runs.
	// What Dozen wrote to mesa.log about a lost GPU device: which D3D12 call the runtime refused. Players send
	// RPCS3.log only, so without this their logs had the failures that came after it and never the cause.
	void log_driver_notes()
	{
		Sleep(300); // the RSX thread may still be writing
		const fs::file f(g_local_dir + "mesa.log");
		if (!f)
			return;
		if (f.size() > 512 * 1024)
			f.seek(f.size() - 512 * 1024);
		std::string text(std::min<u64>(f.size(), 512 * 1024), '\0');
		text.resize(f.read(text.data(), text.size()));

		std::vector<std::string> causes, last;
		for (const auto& line : fmt::split(text, {"\n"}))
		{
			if (line.find("dzn:") == umax || line.find(" param ") != umax || line.find("root sig") != umax || line.find("feature level") != umax)
				continue;
			if (line.find("bad view") != umax || line.find("removed") != umax || line.find("failed") != umax || line.find("clipping") != umax || line.find("skipping") != umax)
				causes.push_back(line.substr(0, 700));
			else
				last.push_back(line.substr(0, 200));
		}
		for (usz i = causes.size() > 25 ? causes.size() - 25 : 0; i < causes.size(); i++)
			sys_log.error("UWP driver: %s", causes[i]);
		for (usz i = last.size() > 40 ? last.size() - 40 : 0; i < last.size(); i++)
			sys_log.notice("UWP driver, last: %s", last[i]);
	}

	DWORD WINAPI xaml_render_thread(void*)
	{
		const xaml_gfx& g = g_xaml_gfx;
		static const float dark[4] = {0.08f, 0.085f, 0.105f, 1};
		bool was_in_game = false;
		u32 frames = 0;
		HRESULT last_hr = S_OK;

		for (;;)
		{
			// Holding View + Menu opens the pause menu (checked here, between frames).
			if (uwp_frontend::poll_pause_combo())
				uwp_xaml::request_pause_menu();

			const bool in_game = uwp_frontend::in_game();
			const shell_state st = effective_state();
			if (!g.sc || !g.rtv || (!in_game && st != shell_state::running))
			{
				// The menu covers the panel: nothing to present.
				g_xaml_have_frame = false;
				g_xaml_frame_live = false;
				was_in_game = false;
				Sleep(33);
				continue;
			}

			const game_frame game = update_game_frame(g.dev, g.ctx, st, in_game && !was_in_game);
			was_in_game = in_game;
			g_xaml_have_frame = game.have_frame;
			g_xaml_frame_live = game.frame_live;

			if (game.have_frame)
			{
				ID3D11Resource* target = nullptr;
				g.rtv->GetResource(&target);
				g.ctx->CopyResource(target, game.texture);
				target->Release();
			}
			else
			{
				g.ctx->ClearRenderTargetView(g.rtv, dark);
			}
			const HRESULT hr_present = g.sc->Present(1, 0);
			if (++frames == 1 || hr_present != last_hr)
				sys_log.notice("UWP: XAML frame %u, state %u, Present: 0x%08x", frames, static_cast<u32>(st), static_cast<u32>(hr_present));
			if (hr_present == DXGI_ERROR_DEVICE_REMOVED || hr_present == DXGI_ERROR_DEVICE_RESET)
			{
				// A lost device fails Present at once: without this the thread spun and logged every call
				// (170000+ lines in a second of a 50 Cent crash log). Once, the reason (hung, reset, driver error).
				// Logged as the fatal error: the whole adapter is gone, and RSX dies a few ms later with a
				// misleading Vulkan "out of video/host memory" (50 Cent, SAW 2, PS Home on .75-.77).
				if (hr_present != last_hr)
				{
					// Before the fatal line: the log can end right after it.
					char d3d12[1536];
					uwp_d3d12_first_failure(d3d12, sizeof(d3d12));
					sys_log.error("UWP D3D12: first failure: %s", d3d12);
					uwp_d3d12_watch_summary(d3d12, sizeof(d3d12));
					sys_log.error("UWP D3D12: %s", d3d12);
					log_driver_notes();
					const HRESULT reason = g.dev->GetDeviceRemovedReason();
					sys_log.fatal("UWP: the GPU device was lost (%s, 0x%08x)",
						reason == DXGI_ERROR_DEVICE_HUNG ? "device hung" : reason == DXGI_ERROR_DEVICE_RESET ? "device reset" :
						reason == DXGI_ERROR_DRIVER_INTERNAL_ERROR ? "driver internal error" : reason == DXGI_ERROR_DEVICE_REMOVED ? "device removed" :
						reason == DXGI_ERROR_INVALID_CALL ? "invalid call" : "other", static_cast<u32>(reason));
				}
				Sleep(100);
			}
			last_hr = hr_present;
		}
		return 0;
	}

	// What the XAML shell shows over the menu: the error screen, or the boot / compile progress (the same
	// rules as show_loading_screen() of the software-drawn menu). UI thread, every tick.
	void fill_overlay_state(uwp_xaml::overlay_state& ov)
	{
		if (uwp_frontend::deleting_game_data())
		{
			ov.loading = true;
			ov.loading_over_game = false;
			ov.loading_title = "Deleting game data";
			ov.loading_detail = "The game starts again when it is done, and installs its data again.";
			ov.loading_done = 0;
			ov.loading_total = 0;
			return;
		}
		if (g_hdd_moving)
		{
			ov.loading = true;
			ov.loading_over_game = false;
			ov.loading_title = "Moving your PS3 hard drive to the USB drive";
			ov.loading_detail = fmt::format("%llu MB copied so far.\n\nThis happens once: installed games, game data and saves move off the "
				"console's small app storage. Please keep the app open until the menu appears.", g_hdd_moved_bytes.load() >> 20);
			ov.loading_done = 0;
			ov.loading_total = 0;
			return;
		}
		const shell_state st = effective_state();
		if (st == shell_state::failed)
		{
			std::string text;
			{
				std::lock_guard lock(g_frame_mutex);
				text = g_fatal_text;
			}
			ov.error = true;
			ov.error_text = text.empty() ? std::string("The emulator stopped after a fatal error.") : text;
			return;
		}
		static bool showing = false;
		if (!uwp_frontend::in_game() || (st != shell_state::booting && st != shell_state::running))
		{
			showing = false;
			return;
		}

		static auto since = std::chrono::steady_clock::now();
		static auto last_shown = std::chrono::steady_clock::now();
		static bool was_compiling = false;
		static auto compile_since = std::chrono::steady_clock::now();

		const bool have_frame = g_xaml_have_frame, frame_live = g_xaml_frame_live;
		const u32 total = g_progr_ptotal, done = g_progr_pdone;
		const u32 ftotal = g_progr_ftotal, fdone = g_progr_fdone;
		const bool compiling = (total && done < total) || (ftotal && fdone < ftotal);
		const std::string text = compiling ? std::string() : std::string(g_progr_text);

		const auto now = std::chrono::steady_clock::now();
		if (compiling && !was_compiling)
			compile_since = now;
		was_compiling = compiling;
		// Over a picture, only when a compile has run 1.5 s (short on-demand compiles don't flash it).
		const bool long_compile = compiling && now - compile_since >= std::chrono::milliseconds(1500);

		if (frame_live || (have_frame && !long_compile) || (!compiling && (text.empty() || st == shell_state::running)))
		{
			showing = false;
			return;
		}
		// The elapsed time covers the whole compile (file by file, stage by stage, with short gaps between):
		// only restart it after 10 s without a screen.
		if (!showing)
		{
			showing = true;
			if (now - last_shown > std::chrono::seconds(10))
				since = now;
		}
		last_shown = now;

		const u64 secs = std::chrono::duration_cast<std::chrono::seconds>(now - since).count();
		std::string title = text, detail;
		if (compiling)
		{
			title = "Compiling PPU code";
			if (ftotal)
				fmt::append(detail, "File %u of %u", fdone, ftotal);
			if (total)
				fmt::append(detail, "%sModule %u of %u", ftotal ? ", " : "", done, total);
			detail += ". ";
		}
		fmt::append(detail, "%u:%02u elapsed.\n\nThe first start of a game or the system menu compiles its code for this console. "
			"Later starts reuse it.", secs / 60, secs % 60);

		ov.loading = true;
		ov.loading_over_game = have_frame;
		ov.loading_title = std::move(title);
		ov.loading_detail = std::move(detail);
		ov.loading_done = done;
		ov.loading_total = total;
	}

	int run_xaml_app()
	{
		uwp_xaml::host h;
		h.create_swap_chain = []() { return create_xaml_swap_chain(); };
		h.launched = []()
		{
			// The PS button (View + Menu) opens the XAML pause menu, not RPCS3's home menu overlay.
			pad::g_uwp_open_pause_menu = uwp_xaml::request_pause_menu;
			// RPCS3 threads need large stacks; give the emulator its own thread.
			CloseHandle(CreateThread(nullptr, 16 * 1024 * 1024, emulator_thread, nullptr, 0, nullptr));
			CloseHandle(CreateThread(nullptr, 1024 * 1024, xaml_render_thread, nullptr, 0, nullptr));
		};
		h.poll_overlay = [](uwp_xaml::overlay_state& ov) { fill_overlay_state(ov); };
		h.suspending = []() { uwp_frontend::suspend_game(); vk::uwp_quick_save_pipeline_cache(1500); uwp_telemetry::on_suspend(); };
		h.resuming = []() { uwp_frontend::resume_game(); uwp_telemetry::on_resume(); };
		// An empty LocalState/system_styles file keeps the standard (Windows 10) control styles.
		h.winui_styles = !fs::is_file(get_local_state_dir() + "system_styles");
		return uwp_xaml::run(h);
	}
}

// Used by the Vulkan renderer's UWP swapchain (Emu/RSX/VK/vkutils/swapchain_uwp.hpp).
void uwp_get_display_size(u32& width, u32& height)
{
	width = c_display_width;
	height = c_display_height;
}

// Game Vault's "Sharper picture (FSR)" (fsr=1 in the start link, uwp_xaml.cpp): FSR output scaling while the game runs
std::atomic<bool> g_gv_link_fsr{false};
std::atomic<int> g_gv_link_fsr_pct{0};   // fsrs=<percent> with it: the strength

void uwp_present_frame(const void* bgra_pixels, u32 width, u32 height)
{
	std::lock_guard spare_lock(g_frame_spare_mutex);
	g_frame_spare.assign(static_cast<const u8*>(bgra_pixels), static_cast<const u8*>(bgra_pixels) + usz{width} * height * 4);
	std::lock_guard lock(g_frame_mutex);
	g_frame_pixels.swap(g_frame_spare);
	g_frame_width = width;
	g_frame_height = height;
	g_frame_serial++;
	g_gv_frames++;
}

// Called by the emulator for unrecoverable errors.
[[noreturn]] void report_fatal_error(std::string_view text, bool /*is_html*/ = false, bool /*include_help_text*/ = true)
{
	sys_log.fatal("%s", text);
	g_state = shell_state::failed;
	logs::listener::sync_all();
	// Keep the red screen up so the user can see it; the emulator thread stops here.
	for (;;)
		Sleep(INFINITE);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	RoInitialize(RO_INIT_MULTITHREADED);

	// Game Vault: a marker that start-up got past the static address-space reservations (vm.cpp), before any log
	fs::write_file(get_local_state_dir() + "started.txt", fs::rewrite, std::string("wWinMain reached\n"));

	// The menu is XAML. An empty LocalState/legacy_ui file selects the software-drawn menu of the
	// earlier builds instead (a way back while the XAML shell is new on the console).
	if (!fs::is_file(get_local_state_dir() + "legacy_ui"))
	{
		if (run_xaml_app() == 0)
			return 0;
		// Application.Start failed before any window: fall through to the software-drawn menu.
		sys_log.error("UWP: the XAML shell didn't start, using the software-drawn menu");
	}

	winrt_min::ICoreApplication* app = nullptr;
	if (FAILED(winrt_min::get_factory(L"Windows.ApplicationModel.Core.CoreApplication", winrt_min::IID_ICoreApplication, &app)))
		return 1;
	auto* source = new view_source();
	app->Run(source);
	source->Release();
	app->Release();
	return 0;
}

void uwp_run_main_queue_if_main_thread()
{
	if (g_main_thread_id && GetCurrentThreadId() == g_main_thread_id)
		run_main_thread_queue();
}
