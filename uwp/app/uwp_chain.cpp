// RPCS3 for Game Vault: test-run timing of the frame's critical chain (LocalState/handoff_stats, see lv2.cpp uwp_handoff).
// Twisted Metal (12-16): the main thread polls with short sleeps for most of the frame while often only one SPU runs.
// - samples every ~2 ms which SPURS workload/task each SPU runs, by time since the last frame ("UWP chain" lines)
// - finds where the polling threads sleep from, what the main thread's loop reads, and which SPU commands write it
// - CPU time of every thread of the process ("UWP CPU budget"), and which logical CPUs share a core ("UWP CPU topology")
#include "stdafx.h"
#include <algorithm>
#include <winsock2.h>
#include <windows.h>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "Emu/System.h"
#include "Emu/IdManager.h"
#include "Emu/Memory/vm.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/PPUDisAsm.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/Modules/cellSpurs.h"
#include "Emu/Cell/timers.hpp"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/uwp_rsx_sampler.h"
#include "util/logs.hpp"
#include "util/sysinfo.hpp"
#include "Utilities/File.h"
#include "Utilities/bin_patch.h"

LOG_CHANNEL(sys_log, "SYS");

extern "C" void* uwp_lazy_lookup(const wchar_t* dll, const char* name); // uwp_lazyresolve.c
extern bool g_uwp_handoff; // lv2.cpp
bool uwp_game_is_played(); // VKPipelineCompiler.cpp

std::string g_uwp_chain_dir; // LocalState with a trailing slash (uwp_main.cpp)
atomic_t<u32> g_uwp_chain_watches{0}; // SPUThread.cpp: watched addresses (process_mfc_cmd compares them around each write)

namespace
{
	constexpr u32 c_bins = 16;     // 10 ms each since the last frame, the last one is 150 ms and later
	constexpr u32 c_watches = 24;
	constexpr u32 c_main_id = 0x1000000;

	struct label_stat
	{
		f64 ms = 0, alone_ms = 0, at_ms = 0;
		std::map<u32, u32> pcs; // LS address / 256 -> samples while alone
	};

	struct time_bin
	{
		f64 ms = 0, spu_ms = 0, main_poll = 0, main_wait = 0, rsx_idle = 0;
		std::map<std::string, f64> labels;
	};

	struct poll_site
	{
		u32 slot = 0, lr[4]{};
		u64 count = 0, us = 0, asked = 0;
		std::string thread;
	};

	struct watch
	{
		atomic_t<u32> addr{0};
		u32 from = 0;       // code address of the load
		u32 last = 0;
		u64 changes = 0;
		std::map<std::string, u32> writers;
	};

	std::mutex s_mutex; // everything below
	std::map<std::string, label_stat> s_labels;
	time_bin s_bins[c_bins];
	std::map<u64, poll_site> s_sites;
	std::map<u64, bool> s_dumped;
	watch s_watches[c_watches];
	std::map<u32, f64> s_semas; // ms the RSX waited on each semaphore address
	std::map<std::string, f64> s_frame_alone; // this frame: ms with one SPU working, by what it ran
	atomic_t<u64> s_flip_at{0};

	// What every SPU does in the late part of a slow frame (from 40 ms on), run-length coded; logged for a few hitches per 10 s
	struct late_track
	{
		std::string name, text, last;
		f64 from = 0;
		u32 parts = 0;
	};
	std::map<u32, late_track> s_late;
	u32 s_late_left = 3;

	u32 ls32(const spu_thread& spu, u32 addr)
	{
		return *reinterpret_cast<const be_t<u32>*>(spu.ls + addr);
	}

	u32 read_guest32(u32 addr)
	{
		return vm::check_addr(addr & -4) ? +vm::_ref<be_t<u32>>(addr & -4) : 0;
	}

	std::string guest_string(u32 addr)
	{
		std::string out;
		for (u32 i = 0; addr && i < 24 && vm::check_addr(addr + i); i++)
		{
			const char c = vm::_ref<char>(addr + i);
			if (c < 0x20 || c > 0x7e)
				break;
			out += c;
		}
		return out;
	}

	// What this SPU is running, from the SPURS kernel's context in its local storage. idle = the kernel itself, looking for work.
	std::string spu_label(const spu_thread& spu, bool& idle)
	{
		idle = false;
		const u32 spurs = spu.spurs_addr;

		if (!spurs || spurs == 0u - 0x80 || !vm::check_addr(spurs) || !vm::check_addr(spurs + 0x1fff))
			return fmt::format("%s (no SPURS)", spu.get_name());

		const u32 wid = ls32(spu, 0x1dc), pc = spu.pc;

		if (pc < 0xa00 + 0x1d00 && pc >= 0x100) // below the policy modules: 0x2700
		{
			idle = true;
			return "SPURS kernel";
		}

		if (wid >= 32)
		{
			idle = true;
			return "SPURS system service";
		}

		auto& cs = const_cast<CellSpurs&>(vm::_ref<CellSpurs>(spurs));
		const auto& info = cs.wklInfo(wid);
		const u32 arg = static_cast<u32>(info.arg), pm = static_cast<u32>(info.addr.addr());
		const auto& names = cs.wklName(wid);
		std::string out = fmt::format("wkl %u", wid);

		if (const std::string a = guest_string(static_cast<u32>(names.nameClass.addr())), b = guest_string(static_cast<u32>(names.nameInstance.addr())); !a.empty() || !b.empty())
			fmt::append(out, " '%s/%s'", a, b);

		if (arg && ls32(spu, 0x27bc) == arg && vm::check_addr(arg) && vm::check_addr(arg + 0x18ff))
		{
			const u32 task = ls32(spu, 0x27d4);
			fmt::append(out, " taskset 0x%x task %u", arg, task);
			if (task < 128)
				fmt::append(out, " elf 0x%x", static_cast<u32>(vm::_ref<CellSpursTaskset>(arg).task_info[task].elf.addr()));
		}
		else
		{
			fmt::append(out, " module 0x%x arg 0x%x", pm, arg);
		}

		return out;
	}

	// Loads in [from, to) whose address is known from registers that calls keep (r2, r13-r31) or that the code builds itself
	void find_loads(const ppu_thread& ppu, u32 from, u32 to, std::vector<std::pair<u32, u32>>& out, std::string& text)
	{
		bool known[32]{};
		u32 val[32]{};
		for (u32 i = 1; i < 32; i++)
			if (i < 3 || i >= 13)
				known[i] = true, val[i] = static_cast<u32>(ppu.gpr[i]);

		for (u32 pc = from; pc < to; pc += 4)
		{
			const u32 op = read_guest32(pc);
			const u32 rt = (op >> 21) & 31, ra = (op >> 16) & 31, rb = (op >> 11) & 31, main = op >> 26, xo = (op >> 1) & 0x3ff;
			const u32 simm = static_cast<u32>(static_cast<s32>(static_cast<s16>(op)));
			bool load = false, ea_known = false;
			u32 ea = 0;

			switch (main)
			{
			case 32: case 33: case 34: case 35: case 40: case 41: case 42: case 43: // lwz lbz lhz lha (and with update)
				load = true, ea_known = !ra || known[ra], ea = (ra ? val[ra] : 0) + simm;
				break;
			case 58: // ld ldu lwa
				load = true, ea_known = !ra || known[ra], ea = (ra ? val[ra] : 0) + (simm & -4);
				break;
			case 31:
				if (xo == 20 || xo == 84 || xo == 23 || xo == 87 || xo == 279 || xo == 21) // lwarx ldarx lwzx lbzx lhzx ldx
					load = true, ea_known = (!ra || known[ra]) && known[rb], ea = (ra ? val[ra] : 0) + val[rb];
				else if (xo == 444 && rt == rb) // mr ra, rs
					known[ra] = known[rt], val[ra] = val[rt];
				else
					known[rt] = known[ra] = false;
				break;
			case 14: val[rt] = (ra ? val[ra] : 0) + simm, known[rt] = !ra || known[ra]; break;
			case 15: val[rt] = (ra ? val[ra] : 0) + (simm << 16), known[rt] = !ra || known[ra]; break;
			case 24: val[ra] = val[rt] | (op & 0xffff), known[ra] = known[rt]; break;
			case 25: val[ra] = val[rt] | (op << 16), known[ra] = known[rt]; break;
			case 7: case 8: case 12: case 13: known[rt] = false; break;
			case 20: case 21: case 23: case 26: case 27: case 28: case 29: case 30: known[ra] = false; break;
			case 18: // bl
				if (op & 1)
					for (u32 i = 0; i < 13; i++)
						if (i != 1 && i != 2)
							known[i] = false;
				break;
			default: break;
			}

			if (!load)
				continue;

			known[rt] = false;

			if (ea_known && ea && vm::check_addr(ea & -4))
			{
				const u32 v = read_guest32(ea);
				// Only whole words go on as pointers
				if (main == 32 || main == 33 || (main == 31 && (xo == 20 || xo == 23)))
					known[rt] = true, val[rt] = v;
				// Not the stack, and not the table of addresses (r2)
				if (ra != 1 && ra != 2)
				{
					fmt::append(text, "\n  load at 0x%x reads 0x%x = 0x%08x", pc, ea, v);
					out.emplace_back(ea & -4, pc);
				}
			}
		}
	}

	std::string disasm(u32 from, u32 to)
	{
		std::string out;
		PPUDisAsm dis_asm(cpu_disasm_mode::normal, vm::g_sudo_addr);
		for (u32 pc = from; pc < to; pc += 4)
		{
			if (!vm::check_addr(pc))
				continue;
			dis_asm.disasm(pc);
			fmt::append(out, "\n  0x%08x: %s", pc, dis_asm.last_opcode);
		}
		return out;
	}

	std::string top_text(const std::map<std::string, f64>& m, usz max, f64 scale, const char* unit)
	{
		std::vector<std::pair<f64, std::string>> v;
		for (const auto& [k, n] : m)
			v.emplace_back(n, k);
		std::sort(v.rbegin(), v.rend());
		std::string out;
		for (usz i = 0; i < v.size() && i < max; i++)
			fmt::append(out, "%s%s %.0f%s", i ? ", " : "", v[i].second, v[i].first * scale, unit);
		return out;
	}
}

// lv2.cpp, after each guest usleep while handoff_stats is on (the sleeping PPU thread itself)
void uwp_chain_poll(ppu_thread& ppu, u64 us, u64 asked)
{
	u32 lr[4]{static_cast<u32>(ppu.lr)};
	u32 sp = static_cast<u32>(ppu.gpr[1]);

	for (u32 i = 1; i < 4; i++)
	{
		const u32 next = read_guest32(sp + 4); // 64-bit back chain, low half
		if (next <= sp || !vm::check_addr(next + 20))
			break;
		lr[i] = read_guest32(next + 20);
		sp = next;
	}

	const u64 key = (u64{lr[0]} << 32 | lr[1]) ^ (u64{lr[2]} * 0x9E3779B97F4A7C15ull) ^ (u64{ppu.id} << 8);
	std::string dump;
	{
		std::lock_guard lock(s_mutex);

		if (s_sites.size() >= 256 && !s_sites.contains(key))
			return;

		auto& site = s_sites[key];
		if (!site.count)
		{
			std::copy(std::begin(lr), std::end(lr), site.lr);
			if (auto n = ppu.ppu_tname.load())
				site.thread = *n;
		}
		site.count++, site.us += us, site.asked += asked;

		if (ppu.id != c_main_id)
			return;

		for (u32 i = 0, n = g_uwp_chain_watches; i < n; i++)
			if (const u32 v = read_guest32(s_watches[i].addr); v != s_watches[i].last)
				s_watches[i].last = v, s_watches[i].changes++;

		// A site the main thread keeps coming back to: log its code once and watch what it reads
		if (site.count < 50 || s_dumped.size() >= 8 || s_dumped.contains(key))
			return;

		s_dumped[key] = true;
		dump = fmt::format("UWP chain: the main thread polls from 0x%x < 0x%x < 0x%x < 0x%x (%u us asked for)\n  registers:", lr[0], lr[1], lr[2], lr[3], asked);
		for (u32 i = 1; i < 32; i++)
			fmt::append(dump, " r%u=0x%x", i, ppu.gpr[i]);

		for (u32 f = 0; f < 3; f++)
		{
			if (!lr[f] || !vm::check_addr(lr[f]))
				continue;
			std::vector<std::pair<u32, u32>> loads;
			fmt::append(dump, "\n code around 0x%x:%s", lr[f], disasm(lr[f] - 0x80, lr[f] + 0x60));
			find_loads(ppu, lr[f] - 0x100, lr[f] + 0x80, loads, dump);

			for (const auto& [addr, from] : loads)
			{
				const u32 n = g_uwp_chain_watches;
				if (n >= c_watches)
					break;
				if (std::any_of(s_watches, s_watches + n, [&](const watch& w) { return w.addr == addr; }))
					continue;
				s_watches[n].from = from, s_watches[n].last = read_guest32(addr);
				s_watches[n].addr = addr;
				g_uwp_chain_watches = n + 1;
			}
		}
	}

	// Game code stays on the console: a file of its own, because RPCS3.log can be sent with reports
	if (fs::file f{g_uwp_chain_dir + "handoff_code.txt", fs::write + fs::create + fs::append})
		f.write(dump + "\n\n");
	sys_log.always()("UWP chain: the main thread polls from 0x%x < 0x%x < 0x%x < 0x%x (code in LocalState/handoff_code.txt)", lr[0], lr[1], lr[2], lr[3]);
}

// SPUThread.cpp process_mfc_cmd, only with watches: before and after each command that writes main memory
void uwp_chain_mfc(spu_thread& spu, bool after, u32* snap)
{
	const u32 n = std::min<u32>(g_uwp_chain_watches, c_watches);

	for (u32 i = 0; i < n; i++)
	{
		const u32 v = read_guest32(s_watches[i].addr);

		if (after && v != snap[i])
		{
			bool idle;
			std::string who = spu_label(spu, idle);
			fmt::append(who, " (LS 0x%x, %s)", spu.pc, spu.ch_mfc_cmd.cmd);
			std::lock_guard lock(s_mutex);
			if (s_watches[i].writers.size() < 32 || s_watches[i].writers.contains(who))
				s_watches[i].writers[who]++;
		}

		snap[i] = v;
	}
}

// uwp_main.cpp main loop, every ~2 ms while handoff_stats is on. On that thread because it also stops the game.
void uwp_chain_tick()
{
	static u64 s_last = 0;
	const u64 now = get_system_time(), flip = s_flip_at;
	const f64 ms = s_last && now > s_last ? std::min<u64>(now - s_last, 20'000) / 1000. : 0.;
	s_last = now;

	if (!ms || !flip || now < flip || !Emu.IsRunning() || !g_fxo->is_init<id_manager::id_map<named_thread<ppu_thread>>>() || !g_fxo->is_init<id_manager::id_map<named_thread<spu_thread>>>())
		return;

	std::vector<std::pair<std::string, u32>> running;
	const f64 late_at = (now - flip) / 1000.;
	idm::select<named_thread<spu_thread>>([&](u32 id, spu_thread& spu)
	{
		const auto st = +spu.state;
		if (late_at >= 40 && late_at < 400 && spu.ls)
		{
			// <task or kernel>@<LS address / 256>, w = waiting, site = C++ path (kind << 16 | command/channel), r = reservation, ea = last MFC address
			bool k;
			std::string l = spu_label(spu, k);
			if (const usz t = l.find(" taskset"); t != umax && !k)
				l = "w" + l.substr(4, 2) + l.substr(l.find(" task ", t) + 1, 8);
			else
				l = k ? "kernel" : l.substr(0, 16);
			const u32 site = atomic_storage<u32>::load(spu.uwp_site);
			std::string what = fmt::format("%s@%x%s%s", l, spu.pc >> 8, st & cpu_flag::wait ? " w" : "", ::is_stopped(st) || ::is_paused(st) ? " stop" : "");
			if (site)
				fmt::append(what, " s%x", site);
			if (site || st & cpu_flag::wait)
				fmt::append(what, " r%x ea%x", spu.raddr, spu.ch_mfc_cmd.eal);
			std::lock_guard lock(s_mutex);
			auto& t = s_late[id];
			if (t.name.empty())
				t.name = spu.get_name();
			if (t.last != what)
			{
				if (!t.last.empty() && t.parts++ < 40)
					fmt::append(t.text, " %.0f:%s", t.from, t.last);
				t.last = std::move(what), t.from = late_at;
			}
		}
		if (::is_stopped(st) || ::is_paused(st) || st & cpu_flag::wait || !spu.ls)
			return;
		bool idle;
		std::string label = spu_label(spu, idle);
		if (!idle)
			running.emplace_back(std::move(label), spu.pc);
	});

	u32 main_code = 0;
	bool main_slept = false;
	idm::select<named_thread<ppu_thread>>([&](u32 id, ppu_thread& ppu)
	{
		if (id == c_main_id)
			main_code = ppu.uwp_cur_code, main_slept = ppu.uwp_sleep_t != 0;
	});

	const u32 phase = rsx::g_uwp_rsx_where.observe() >> 16;
	const f64 at = (now - flip) / 1000.;
	const u32 sema = rsx::g_uwp_sema_wait_addr.observe();

	std::lock_guard lock(s_mutex);
	auto& bin = s_bins[std::min<u32>(static_cast<u32>(at / 10.), c_bins - 1)];
	bin.ms += ms;
	bin.spu_ms += ms * running.size();
	if (main_code == 141 && main_slept)
		bin.main_poll += ms;
	else if (main_code && main_slept)
		bin.main_wait += ms;
	if (sema || phase == rsx::uwp_phase_fifo_idle || phase == rsx::uwp_phase_semaphore || phase == rsx::uwp_phase_fifo_wait)
		bin.rsx_idle += ms;

	if (sema)
	{
		s_semas[sema] += ms;

		// Who releases it? Watched like the memory the main thread polls
		if (const u32 n = g_uwp_chain_watches; n < c_watches && std::none_of(s_watches, s_watches + n, [&](const watch& w) { return w.addr == (sema & -4); }))
		{
			s_watches[n].from = 0, s_watches[n].last = read_guest32(sema);
			s_watches[n].addr = sema & -4;
			g_uwp_chain_watches = n + 1;
		}
	}

	for (const auto& [label, pc] : running)
	{
		auto& st = s_labels[label];
		st.ms += ms, st.at_ms += ms * at;
		bin.labels[label] += ms;
		if (running.size() == 1)
		{
			st.alone_ms += ms;
			st.pcs[pc >> 8]++;
			s_frame_alone[label] += ms;
		}
	}
}

// lv2.cpp uwp_handoff_frame, every flip on the RSX thread; returns what ran alone on one SPU in that frame
std::string uwp_chain_flip(bool log)
{
	std::lock_guard lock(s_mutex);
	const u64 flip_now = get_system_time(), flip_before = s_flip_at;
	if (!s_late.empty())
	{
		if (flip_now - flip_before >= 80'000 && s_late_left)
		{
			s_late_left--;
			std::string late;
			for (const auto& [id, t] : s_late)
				fmt::append(late, "\n  %s:%s %.0f:%s", t.name, t.text, t.from, t.last);
			sys_log.always()("UWP late frame (%u ms), SPUs from 40 ms on:%s", (flip_now - flip_before) / 1000, late);
		}
		s_late.clear();
	}
	s_flip_at = flip_now;
	std::string out;
	if (log && !s_frame_alone.empty())
		out = " | only one SPU working: " + top_text(s_frame_alone, 3, 1., " ms");
	s_frame_alone.clear();
	return out;
}

// Every 10 s (lv2.cpp uwp_handoff_report)
void uwp_chain_report(f64 nf)
{
	std::lock_guard lock(s_mutex);
	s_late_left = 3;

	std::vector<std::pair<f64, std::string>> v;
	for (const auto& [name, st] : s_labels)
	{
		std::vector<std::pair<u32, u32>> pcs;
		u32 total = 0;
		for (const auto& [pc, n] : st.pcs)
			pcs.emplace_back(n, pc), total += n;
		std::sort(pcs.rbegin(), pcs.rend());
		std::string text = fmt::format("[%s: %.1f SPU ms/frame, %.1f ms/frame as the only SPU, on average %.0f ms into the frame", name, st.ms / nf, st.alone_ms / nf, st.at_ms / std::max(st.ms, 0.001));
		for (usz i = 0; i < pcs.size() && i < 4; i++)
			fmt::append(text, "%s0x%x00 %u%%", i ? ", " : "; alone at LS ", pcs[i].second, pcs[i].first * 100 / total);
		v.emplace_back(st.alone_ms * 1000 + st.ms, text + "]");
	}
	std::sort(v.rbegin(), v.rend());
	std::string text;
	for (usz i = 0; i < v.size() && i < 10; i++)
		text += " " + v[i].second;
	sys_log.always()("UWP chain SPU work:%s", text);

	text.clear();
	for (u32 b = 0; b < c_bins; b++)
	{
		const auto& bin = s_bins[b];
		if (bin.ms < nf * 0.2)
			continue;
		fmt::append(text, "\n  %u%s ms (%.1f ms/frame): %.1f SPUs working, main thread polls %.0f%%, other wait %.0f%%, RSX idle %.0f%% | %s", b * 10, b == c_bins - 1 ? "+" : fmt::format("-%u", b * 10 + 10),
			bin.ms / nf, bin.spu_ms / bin.ms, 100. * bin.main_poll / bin.ms, 100. * bin.main_wait / bin.ms, 100. * bin.rsx_idle / bin.ms, top_text(bin.labels, 3, 100. / bin.ms, "%"));
	}
	sys_log.always()("UWP chain by time since the last frame:%s", text);

	std::vector<const poll_site*> sites;
	for (const auto& [key, site] : s_sites)
		sites.push_back(&site);
	std::sort(sites.begin(), sites.end(), [](const poll_site* a, const poll_site* b) { return a->count > b->count; });
	text.clear();
	for (usz i = 0; i < sites.size() && i < 10; i++)
		fmt::append(text, " [%s at 0x%x < 0x%x < 0x%x < 0x%x: %.1f x, %.1f ms/frame, asks for %.0f us]", sites[i]->thread, sites[i]->lr[0], sites[i]->lr[1], sites[i]->lr[2], sites[i]->lr[3],
			sites[i]->count / nf, sites[i]->us / 1000. / nf, 1. * sites[i]->asked / sites[i]->count);
	sys_log.always()("UWP chain usleep from:%s", text);

	if (const u32 n = g_uwp_chain_watches)
	{
		text.clear();
		for (u32 i = 0; i < n; i++)
		{
			auto& w = s_watches[i];
			const auto sema = s_semas.find(w.addr);
			if (!w.changes && w.writers.empty() && sema == s_semas.end())
				continue;
			fmt::append(text, "\n  0x%x (read at 0x%x, now 0x%08x): changed %.1f x/frame", w.addr.load(), w.from, w.last, w.changes / nf);
			if (sema != s_semas.end())
				fmt::append(text, ", the RSX waited %.1f ms/frame on this semaphore", sema->second / nf);
			std::vector<std::pair<u32, std::string>> by;
			for (const auto& [who, c] : w.writers)
				by.emplace_back(c, who);
			std::sort(by.rbegin(), by.rend());
			for (usz j = 0; j < by.size() && j < 3; j++)
				fmt::append(text, "%s%s %u x", j ? ", " : "; SPU writes: ", by[j].second, by[j].first);
			if (by.empty())
				text += "; not written by an SPU (a PPU thread or the RSX)";
			w.changes = 0, w.writers.clear();
		}
		sys_log.always()("UWP chain polled memory (%u addresses watched):%s", n, text.empty() ? std::string(" none changed") : text);
	}

	s_labels.clear(), s_sites.clear(), s_semas.clear();
	for (auto& bin : s_bins)
		bin = {};
}

// CPU time of every thread of the process since the last call (10 s)
void uwp_cpu_budget_report()
{
	using next_fn = LONG(NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
	using query_fn = LONG(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
	using desc_fn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
	using file_fn = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);
	static const auto next_thread = reinterpret_cast<next_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtGetNextThread"));
	static const auto query_thread = reinterpret_cast<query_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtQueryInformationThread"));
	static const auto get_desc = reinterpret_cast<desc_fn>(uwp_lazy_lookup(L"kernel32.dll", "GetThreadDescription"));
	static const auto get_file = reinterpret_cast<file_fn>(uwp_lazy_lookup(L"kernel32.dll", "GetModuleFileNameW"));

	if (!next_thread)
	{
		sys_log.always()("UWP CPU budget: NtGetNextThread is missing on this device");
		return;
	}

	const auto ft = [](const FILETIME& t) { return (u64{t.dwHighDateTime} << 32 | t.dwLowDateTime) / 10; };
	static std::map<DWORD, u64> s_prev;
	static u64 s_prev_at = 0, s_prev_total = 0;
	std::map<DWORD, u64> now_times;
	std::vector<std::pair<u64, std::string>> top;
	const u64 now = get_system_time();
	u64 sum = 0;
	u32 count = 0;

	const auto narrow_text = [](const wchar_t* w) { std::string s; for (; w && *w && s.size() < 48; w++) s += *w < 0x7f ? static_cast<char>(*w) : '?'; return s; };

	LONG status = 0;
	for (HANDLE cur = nullptr, next = nullptr;; cur = next)
	{
		status = next_thread(GetCurrentProcess(), cur, THREAD_QUERY_INFORMATION, 0, 0, &next);
		if (cur)
			CloseHandle(cur);
		if (status < 0)
			break;

		FILETIME create, exit, kernel, user;
		const DWORD tid = GetThreadId(next);
		if (!GetThreadTimes(next, &create, &exit, &kernel, &user))
			continue;

		count++;
		const u64 t = ft(kernel) + ft(user);
		now_times[tid] = t;
		const auto it = s_prev.find(tid);
		// A thread not seen before started within the window (or this is the first call)
		const u64 used = it == s_prev.end() ? (s_prev_at ? t : 0) : t >= it->second ? t - it->second : t;
		sum += used;
		if (used < 20'000)
			continue;

		std::string name;
		if (PWSTR desc = nullptr; get_desc && SUCCEEDED(get_desc(next, &desc)) && desc)
		{
			name = narrow_text(desc);
			LocalFree(desc);
		}
		if (name.empty())
		{
			void* start = nullptr;
			MEMORY_BASIC_INFORMATION mem{};
			wchar_t path[MAX_PATH]{};
			if (query_thread && query_thread(next, 9 /* Win32 start address */, &start, sizeof(start), nullptr) >= 0 && start && VirtualQuery(start, &mem, sizeof(mem)) && get_file && mem.Type == MEM_IMAGE)
			{
				get_file(static_cast<HMODULE>(mem.AllocationBase), path, MAX_PATH);
				const wchar_t* file = wcsrchr(path, L'\\');
				name = fmt::format("%s+0x%x", narrow_text(file ? file + 1 : path), reinterpret_cast<u64>(start) - reinterpret_cast<u64>(mem.AllocationBase));
			}
			else
			{
				name = fmt::format("unnamed, start %p", start);
			}
		}
		top.emplace_back(used, fmt::format("%s (tid %u, priority %d, kernel %.0f%% of its total)", name, tid, GetThreadPriority(next), t ? 100. * ft(kernel) / t : 0.));
	}

	FILETIME create, exit, kernel, user;
	const u64 total = GetProcessTimes(GetCurrentProcess(), &create, &exit, &kernel, &user) ? ft(kernel) + ft(user) : 0;

	if (s_prev_at && now > s_prev_at)
	{
		const f64 span = static_cast<f64>(now - s_prev_at);
		std::sort(top.rbegin(), top.rend());
		std::string text;
		u64 listed = 0;
		for (usz i = 0; i < top.size() && i < 15; i++)
			fmt::append(text, "\n  %5.1f%% %s", 100. * top[i].first / span, top[i].second), listed += top[i].first;
		sys_log.always()("UWP CPU budget: %.2f of %u logical CPUs busy (threads seen %.2f), %u threads, the rest after these %.1f%% of one CPU:%s",
			(total - s_prev_total) / span, utils::get_thread_count(), sum / span, count, 100. * (sum - listed) / span, text);
	}

	s_prev = std::move(now_times), s_prev_at = now, s_prev_total = total;
}

// At start, with handoff_stats: which logical CPUs share a core, and how much a busy neighbour costs (~0.5 s)
void uwp_log_cpu_topology()
{
	using affinity_fn = DWORD_PTR(WINAPI*)(HANDLE, DWORD_PTR);
	using info_fn = BOOL(WINAPI*)(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION, PDWORD);
	const auto set_affinity = reinterpret_cast<affinity_fn>(uwp_lazy_lookup(L"kernel32.dll", "SetThreadAffinityMask"));
	const auto get_info = reinterpret_cast<info_fn>(uwp_lazy_lookup(L"kernel32.dll", "GetLogicalProcessorInformation"));

	std::string text;
	if (DWORD size = 0; get_info && !get_info(nullptr, &size) && size)
	{
		std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
		if (get_info(info.data(), &size))
		{
			for (const auto& e : info)
			{
				if (e.Relationship == RelationProcessorCore)
					fmt::append(text, " core 0x%x", static_cast<u64>(e.ProcessorMask));
				else if (e.Relationship == RelationCache && e.Cache.Level == 3)
					fmt::append(text, " L3 0x%x (%u KB)", static_cast<u64>(e.ProcessorMask), static_cast<u32>(e.Cache.Size >> 10));
			}
		}
	}
	sys_log.always()("UWP CPU topology: what Windows says:%s", text.empty() ? std::string(" nothing") : text);

	if (!set_affinity)
		return;

	const auto work = [](u64 us)
	{
		const u64 end = get_system_time() + us;
		u64 rounds = 0, x = 1, y = 2, z = 3, w = 4;
		while (get_system_time() < end)
		{
			for (u32 i = 0; i < 2000; i++)
			{
				x = x * 0x9E3779B97F4A7C15ull + 1, y = (y ^ x) + i, z += y >> 3, w ^= z << 1;
#if defined(__clang__) || defined(__GNUC__)
				__asm__ volatile("" : "+r"(x), "+r"(y), "+r"(z), "+r"(w));
#endif
			}
			rounds++;
		}
		return rounds;
	};

	const DWORD_PTR before = set_affinity(GetCurrentThread(), 1);
	if (!before)
	{
		sys_log.always()("UWP CPU topology: threads can't be placed on one CPU here (error %u)", GetLastError());
		return;
	}

	work(20'000);
	const u64 alone = std::max<u64>(work(40'000), 1);
	text.clear();
	for (u32 cpu = 1; cpu < std::min<u32>(utils::get_thread_count(), 16); cpu++)
	{
		atomic_t<u32> state = 0;
		std::thread other([&]()
		{
			state = set_affinity(GetCurrentThread(), DWORD_PTR{1} << cpu) ? 1 : 2;
			while (state == 1)
				work(1000);
		});
		while (!state)
			std::this_thread::yield();
		const bool placed = state == 1;
		const u64 both = work(40'000);
		state = 3;
		other.join();
		fmt::append(text, " CPU %u %s;", cpu, placed ? fmt::format("%.0f%%", 100. * both / alone) : std::string("n/a"));
	}
	set_affinity(GetCurrentThread(), before);
	sys_log.always()("UWP CPU topology: speed of CPU 0 while another one is busy (well under 100%% = they share a core):%s", text);
}

// ---- Twisted Metal (BCUS98106) ----

// Emulator::Load, after the player's own patches. Nothing happens for other games or without the files.
void uwp_append_game_patches(patch_engine& engine, const std::string& title_id)
{
	if (title_id != "BCUS98106")
		return;

	if (fs::is_file(g_uwp_chain_dir + "tm_mlaa_off"))
	{
		// SPU edge smoothing (EDGE MLAA) off: "Disable SPU MLAA" by Whatcookie, from RPCS3's community patch file.
		// Found by the hash of the game's SPU program, so another version of the game is left alone.
		patch_engine::patch_info info;
		info.description = "Disable SPU MLAA (built in)";
		info.author = "Whatcookie";
		info.patch_version = "1.5";
		info.titles["Twisted Metal"][title_id]["All"].enabled = true;
		for (const auto& [offset, value] : {std::pair<u32, u32>{0x33b0, 0x40800017}, {0x373c, 0x4080001f}}) // il r23,0 / il r31,0
		{
			patch_engine::patch_data data;
			data.type = patch_type::be32;
			data.offset = offset;
			data.original_offset = fmt::format("0x%08x", offset);
			data.original_value = fmt::format("0x%08x", value);
			data.value.long_value = value;
			info.data_list.push_back(std::move(data));
		}
		engine.append_builtin(title_id + "-SPU-82b3399c8e6533ba991eedb0e139bf20c7783bac", std::move(info));
		sys_log.always()("UWP: Twisted Metal: SPU MLAA off (patch by Whatcookie); \"SPU executable hash: SPU-82b3... (<- 2)\" below means it was applied");
	}

	// Game Vault 12-16: on by default at level 2 (real matches on the Series X: 8.7 -> about 10.5 fps, picture normal).
	// LocalState/tm_postfx_off holding 0 brings the blur back, 1 removes only the motion blur.
	std::string postfx_text = "2";
	if (fs::file f{g_uwp_chain_dir + "tm_postfx_off"})
		postfx_text = f.to_string();
	if (postfx_text.find('0') != umax)
		sys_log.always()("UWP: Twisted Metal: post-processing blur kept on (LocalState/tm_postfx_off holds 0)");
	else
	{
		// Game Vault 12-16: the SPU post-processing (SpuPostFX thread, 'PostFxJobQueue') takes about two of the six SPUs.
		// Two of its passes only run when the game switches them on, each through its own setter that keeps a flag the
		// SpuPostFX thread reads every frame (the game calls both with 0 itself, e.g. at 0x10d0d0):
		//  0x5a9034 (flag at 0x18de181, frame field +0x14): a blur pass, most likely the motion blur
		//  0x5a0aa0 (flag at 0x18dcde0, frame field +0x15, focus distances 2000/10000): the distance blur (depth of field)
		// The patch makes each setter always store "off" ("clrlwi r3,r3,24" -> "li r3,0"), so the game's own off path
		// runs: those passes and the helper they share are not queued; bloom, colour grading and the final image remain.
		// Found in the owner's game (BCUS98106 01.00); the hash below makes sure only that executable is changed.
		const int level = postfx_text.find('1') != umax ? 1 : 2;
		patch_engine::patch_info info;
		info.description = "Game Vault: post-processing blur off";
		info.author = "Game Vault";
		info.patch_version = "1.0";
		info.titles["Twisted Metal"][title_id]["All"].enabled = true;
		std::vector<std::pair<u32, u32>> words{{0x5a9038, 0x38600000}};
		if (level >= 2)
			words.emplace_back(0x5a0aa4, 0x38600000);
		for (const auto& [offset, value] : words)
		{
			patch_engine::patch_data data;
			data.type = patch_type::be32;
			data.offset = offset;
			data.original_offset = fmt::format("0x%08x", offset);
			data.original_value = fmt::format("0x%08x", value);
			data.value.long_value = value;
			info.data_list.push_back(std::move(data));
		}
		engine.append_builtin(title_id + "-PPU-424b7d9815818fceff287387f84a8f92e27a1230", std::move(info));
		sys_log.always()("UWP: Twisted Metal: PostFx off level %d (%s); \"PPU executable hash: PPU-424b... (<- %u)\" below means it was applied", level,
			level >= 2 ? "motion blur and depth of field" : "motion blur", ::size32(words));
	}

	// LocalState/tm_postfx_skip (test): hex mask of the SpuPostFX thread's stage calls (0x657d1c-0x657d94) that always get
	// 0 = "nothing new this frame" instead of the flag in r28 ("ori r4,r28,0" -> "li r4,0"); bit 0 = first call
	if (fs::file f{g_uwp_chain_dir + "tm_postfx_skip"})
	{
		const u32 mask = std::strtoul(f.to_string().c_str(), nullptr, 16);
		static constexpr u32 calls[] = {0x657d20, 0x657d30, 0x657d3c, 0x657d48, 0x657d54, 0x657d60, 0x657d6c, 0x657d78, 0x657d84, 0x657d90};
		patch_engine::patch_info info;
		info.description = "Game Vault: post-processing stages skipped (test)";
		info.author = "Game Vault";
		info.patch_version = "1.0";
		info.titles["Twisted Metal"][title_id]["All"].enabled = true;
		for (u32 i = 0; i < std::size(calls); i++)
		{
			if (!(mask >> i & 1))
				continue;
			patch_engine::patch_data data;
			data.type = patch_type::be32;
			data.offset = calls[i];
			data.original_offset = fmt::format("0x%08x", calls[i]);
			data.original_value = "0x38800000";
			data.value.long_value = 0x38800000;
			info.data_list.push_back(std::move(data));
		}
		sys_log.always()("UWP: Twisted Metal: PostFx stages skipped, mask 0x%x", mask);
		engine.append_builtin(title_id + "-PPU-424b7d9815818fceff287387f84a8f92e27a1230", std::move(info));
	}

	// LocalState/tm_postfx_lite holding 1 (test, off by default): the largest post-processing pass that is always on runs
	// every second frame. The SpuPostFX thread calls ten stages a frame; with level 2 above, sampling showed the rest of
	// the SPU time in these (share of all post-processing SPU time before the blur was removed): 0x654b18 18% (job
	// 0xe19d80: a tiled pass over the frame that reads the depth range, likely ambient occlusion or depth fog), 0x6550d8
	// 14%, 0x653288 8%, 0x652198 7% + its helpers 6%, the rest under 2%. Each stage has a path of its own for "nothing new
	// this frame" (argument 0): it only queues the closing sync, so the SpuPostFX thread's waits still end. On even
	// frames (the game's frame counter in the frame record) 0x654b18 now gets 0 instead of the flag:
	//   0x654b24 "clrlwi r3,r4,24" -> branch to:  clrlwi r3,r4,24 / lis r4,0xf5 / lwz r4,-0x5c30(r4) [frame record]
	//   / lwz r4,0(r4) [frame counter] / clrlwi r4,r4,31 / and r3,r3,r4 / branch back (r4 is set again before its next use)
	// Risk: that pass's result is a frame old every second frame (if it is ambient occlusion: shading that lags a frame).
	if (fs::file f{g_uwp_chain_dir + "tm_postfx_lite"}; f && f.to_string().find('1') != umax)
	{
		patch_engine::patch_info info;
		info.description = "Game Vault: post-processing pass every second frame";
		info.author = "Game Vault";
		info.patch_version = "1.0";
		info.titles["Twisted Metal"][title_id]["All"].enabled = true;
		const auto add_word = [&](patch_type type, u32 offset, u64 value)
		{
			patch_engine::patch_data data;
			data.type = type;
			data.offset = offset;
			data.original_offset = fmt::format("0x%08x", offset);
			data.original_value = fmt::format("0x%x", value);
			data.value.long_value = value;
			info.data_list.push_back(std::move(data));
		};
		// calloc: offset low bits 2 = read + execute; 6 instructions, the branch back is added by the patch engine
		add_word(patch_type::code_alloc, 0x654b24 | 2, 6);
		for (const u32 word : {0x5483063eu, 0x3c8000f5u, 0x8084a3d0u, 0x80840000u, 0x548407feu, 0x7c632038u})
			add_word(patch_type::be32, 0, word);
		engine.append_builtin(title_id + "-PPU-424b7d9815818fceff287387f84a8f92e27a1230", std::move(info));
		sys_log.always()("UWP: Twisted Metal: PostFx lite 1: the depth pass (0x654b18) runs every second frame");
	}
}

// LocalState/tm_dump (test run): in a match, 60 s of samples of the SPU post-processing jobs, then the game's memory that
// is needed to find the code that starts them, into LocalState/tm_dump_out. Copies of the owner's game for work on this
// console only: no log or report takes files from there.
namespace
{
	struct job_code
	{
		u32 page = 0, snaps = 0;
		f64 ms = 0;
	};

	std::map<u64, job_code> s_jobs;
	f64 s_job_ms = 0;
	bool s_dump_done = false;

	// 1742 hung on the first range: a page RPCS3 maps but the Xbox app has not committed yet (lazy commit) faults on the
	// first touch, and on a thread that is no emulator thread that fault never returned. Each 4 KB page is now asked first
	// (VirtualQuery: committed and readable), others are written as zeros.
	bool host_readable(const void* ptr)
	{
		MEMORY_BASIC_INFORMATION mem{};
		if (!VirtualQuery(ptr, &mem, sizeof(mem)) || mem.State != MEM_COMMIT)
			return false;
		const DWORD p = mem.Protect & 0xff;
		return !(mem.Protect & PAGE_GUARD) && p != PAGE_NOACCESS && p != PAGE_EXECUTE;
	}

	u32 copy_guest(std::vector<u8>& out, u32 from, u32 size)
	{
		out.assign(size, 0);
		u32 copied = 0;
		for (u32 at = 0; at < size; at += 4096)
		{
			const u8* src = vm::get_super_ptr<u8>(from + at);
			if (vm::check_addr(from + at) && host_readable(src))
				std::memcpy(out.data() + at, src, std::min<u32>(4096, size - at)), copied++;
		}
		return copied;
	}

	// In pieces of 4 MB, one file each, with a log line per piece (a hang shows where)
	bool dump_range(const std::string& dir, const char* name, u32 from, u32 size)
	{
		bool ok = true;
		for (u32 at = 0; at < size; at += 0x400000)
		{
			const u32 part = std::min<u32>(0x400000, size - at);
			sys_log.always()("UWP: Twisted Metal dump: %s 0x%08x (%u KB)...", name, from + at, part >> 10);
			std::vector<u8> data;
			const u32 pages = copy_guest(data, from + at, part);
			const bool w = fs::write_file(dir + fmt::format("%s_%08x.bin", name, from + at), fs::rewrite, data);
			sys_log.always()("UWP: Twisted Metal dump: %s 0x%08x: %u of %u pages readable, %s", name, from + at, pages, part / 4096, w ? "written" : "NOT written");
			ok &= w;
		}
		return ok;
	}

	void dump_memory(std::string dir, f64 job_ms);
	atomic_t<bool> s_dump_running{false};
}

void uwp_tm_dump_tick()
{
	static u64 s_last = 0;
	const u64 now = get_system_time();
	const f64 ms = s_last && now > s_last ? std::min<u64>(now - s_last, 20'000) / 1000. : 0.;
	s_last = now;

	static const bool s_mem_only = []
	{
		fs::file f{g_uwp_chain_dir + "tm_dump"};
		return f && f.to_string().find("mem") != umax;
	}();

	if (s_dump_running || s_dump_done || !ms || !Emu.IsRunning() || Emu.GetTitleID() != "BCUS98106" || !g_fxo->is_init<id_manager::id_map<named_thread<ppu_thread>>>() || !g_fxo->is_init<id_manager::id_map<named_thread<spu_thread>>>())
		return;

	if (!uwp_game_is_played())
		return;

	const std::string dir = g_uwp_chain_dir + "tm_dump_out/";
	bool active = false;

	idm::select<named_thread<spu_thread>>([&](u32, spu_thread& spu)
	{
		const auto st = +spu.state;
		if (::is_stopped(st) || ::is_paused(st) || st & cpu_flag::wait || !spu.ls)
			return;
		bool idle;
		if (spu_label(spu, idle).find("PostFx") == umax || idle)
			return;

		active = true;
		const u32 page = spu.pc & 0x3ff00;
		u64 hash = 0xcbf29ce484222325ull ^ page;
		for (u32 i = 0; i < 256; i += 8)
			hash = (hash ^ *reinterpret_cast<const u64*>(spu.ls + page + i)) * 0x100000001b3ull;

		if (s_jobs.size() >= 2048 && !s_jobs.contains(hash))
			return;
		auto& job = s_jobs[hash];
		job.page = page, job.ms += ms;

		// Two copies of the local storage for each piece of code that takes real time, at different moments
		static u32 s_files = 0;
		if (!s_mem_only && s_files < 64 && ((job.snaps == 0 && job.ms >= 20) || (job.snaps == 1 && job.ms >= 200)))
		{
			std::vector<u8> data(spu.ls, spu.ls + SPU_LS_SIZE);
			const auto* regs = reinterpret_cast<const u8*>(spu.gpr.data());
			data.insert(data.end(), regs, regs + sizeof(spu.gpr));
			if (!s_files)
				fs::create_path(dir);
			fs::write_file(dir + fmt::format("ls_%016x_%u_pc%05x.bin", hash, job.snaps, spu.pc), fs::rewrite, data);
			job.snaps++, s_files++;
		}
	});

	if (active)
		s_job_ms += ms;

	static u64 s_note = 0;
	if (active && now - s_note >= 10'000'000)
	{
		s_note = now;
		sys_log.always()("UWP: Twisted Metal dump: %.0f of 60 s of post-processing sampled, stay in the match", s_job_ms / 1000.);
	}

	if (s_job_ms < 60'000 && !(s_mem_only && s_job_ms >= 1'000))
		return;

	s_dump_done = true;

	// On its own thread: the app's main loop must keep running whatever the copy does
	s_dump_running = true;
	std::thread([dir, ms = s_job_ms]() { dump_memory(dir, ms); s_dump_running = false; }).detach();
}

namespace
{
void dump_memory(std::string dir, f64 job_ms)
{
	if (!Emu.IsRunning() || !g_fxo->is_init<id_manager::id_map<named_thread<ppu_thread>>>())
		return;

	fs::create_path(dir);

	// Reads that never fault (see host_readable)
	const auto safe32 = [](u32 addr) -> u32
	{
		addr &= -4;
		return vm::check_addr(addr) && host_readable(vm::get_super_ptr<u8>(addr)) ? +*vm::get_super_ptr<be_t<u32>>(addr) : 0;
	};

	std::string index = fmt::format("post-processing sampled for %.0f ms\nSPU code by time (hash, LS page, ms, copies):\n", job_ms);
	std::vector<std::pair<f64, u64>> order;
	for (const auto& [hash, job] : s_jobs)
		order.emplace_back(job.ms, hash);
	std::sort(order.rbegin(), order.rend());
	for (const auto& [t, hash] : order)
		fmt::append(index, "%016x 0x%05x %.0f %u\n", hash, s_jobs[hash].page, t, s_jobs[hash].snaps);

	idm::select<named_thread<ppu_thread>>([&](u32 id, ppu_thread& ppu)
	{
		const std::string name = ppu.get_name();
		if (name.find("SpuPostFX") == umax && id != c_main_id)
			return;
		fmt::append(index, "\n%s cia=0x%x lr=0x%x\n registers:", name, ppu.cia, ppu.lr);
		for (u32 i = 0; i < 32; i++)
			fmt::append(index, " r%u=0x%x", i, ppu.gpr[i]);
		index += "\n stack return addresses:";
		for (u32 sp = static_cast<u32>(ppu.gpr[1]), n = 0; n < 16; n++)
		{
			const u32 next = safe32(sp + 4);
			if (next <= sp || !vm::check_addr(next + 20))
				break;
			fmt::append(index, " 0x%x", safe32(next + 20));
			sp = next;
		}
		index += "\n";
	});

	// The list first: it is small and says what the rest is
	bool ok = fs::write_file(dir + "index.txt", fs::rewrite, index);
	sys_log.always()("UWP: Twisted Metal dump: index.txt %s", ok ? "written" : "NOT written");

	// The game's program and its data; the SPURS and job queue objects; the labels the RSX and the jobs use
	ok &= dump_range(dir, "main", 0x10000, 0x1bf0000);
	ok &= dump_range(dir, "spurs", 0x40000000, 0x100000);
	ok &= dump_range(dir, "labels", 0x50300000, 0x10000);

	// Job descriptors: follow the pointers in the post-processing job queue (object at 0x40021380), two levels
	std::map<u32, bool> seen;
	std::vector<u32> todo;
	const auto scan = [&](u32 from, u32 size)
	{
		for (u32 a = from; a < from + size; a += 4)
			if (const u32 v = safe32(a) & ~0x3ffu; v >= 0x1c00000 && v - 0x40000000 >= 0x100000 && seen.size() < 4096 && vm::check_addr(v) && host_readable(vm::get_super_ptr<u8>(v)) && seen.emplace(v, true).second)
				todo.push_back(v);
	};
	scan(0x40021000, 0x4000);
	for (usz i = 0, first = todo.size(); i < first; i++)
		scan(todo[i], 0x400);
	std::vector<u8> blocks;
	for (const u32 v : todo)
	{
		const be_t<u32> head = v;
		const auto* bytes = reinterpret_cast<const u8*>(&head);
		blocks.insert(blocks.end(), bytes, bytes + 4);
		std::vector<u8> data;
		copy_guest(data, v, 0x400);
		blocks.insert(blocks.end(), data.begin(), data.end());
	}
	ok &= fs::write_file(dir + "job_blocks.bin", fs::rewrite, blocks);

	sys_log.always()("UWP: Twisted Metal dump %s: LocalState/tm_dump_out (%u code pieces, %u job blocks)", ok ? "done" : "FAILED to write a file", ::size32(s_jobs), ::size32(todo));
}
}

// ---- CPU placement (LocalState/cpu_place, read every second by uwp_main.cpp) ----
// The Series X gives the app 4 cores with 2 logical CPUs each; a logical CPU runs at ~69% while its sibling is busy
// ("UWP CPU topology", 12-16). Windows spreads threads, but the emulator has more busy threads (6 SPUs, RSX, PPU,
// pipeline workers) than cores, so the thread a game waits on most shares its core. With cpu_place:
//  1 = the busiest SPU thread gets a core of its own; every other thread of the app runs on the other 3 cores
//  2 = the two busiest emulator threads (SPU, PPU or RSX) get a core each; the rest share the other 2
// Re-ranked every 2 s from the threads' CPU time; a thread only loses its core to one at least 10% busier.
// Missing file or 0: nothing set (and the threads get all CPUs back when it was on).
void uwp_cpu_place_tick(u32 mode)
{
	using next_fn = LONG(NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
	using desc_fn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
	using affinity_fn = DWORD_PTR(WINAPI*)(HANDLE, DWORD_PTR);
	using info_fn = BOOL(WINAPI*)(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION, PDWORD);
	static const auto next_thread = reinterpret_cast<next_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtGetNextThread"));
	static const auto get_desc = reinterpret_cast<desc_fn>(uwp_lazy_lookup(L"kernel32.dll", "GetThreadDescription"));
	static const auto set_affinity = reinterpret_cast<affinity_fn>(uwp_lazy_lookup(L"kernel32.dll", "SetThreadAffinityMask"));
	static const auto get_info = reinterpret_cast<info_fn>(uwp_lazy_lookup(L"kernel32.dll", "GetLogicalProcessorInformation"));

	static u32 s_tick = 0, s_mode = 0;
	static bool s_applied = false, s_logged_missing = false;
	static std::map<DWORD, u64> s_prev;
	static std::vector<DWORD> s_owner; // thread on each reserved core
	static std::vector<u64> s_cores;   // masks of the physical cores, as Windows reports them

	if (!next_thread || !set_affinity)
	{
		if (mode && !s_logged_missing)
			sys_log.always()("UWP: CPU placement: not possible on this device (NtGetNextThread/SetThreadAffinityMask missing)");
		s_logged_missing = true;
		return;
	}

	if (s_cores.empty())
	{
		if (DWORD size = 0; get_info && !get_info(nullptr, &size) && size)
		{
			std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
			if (get_info(info.data(), &size))
				for (const auto& e : info)
					if (e.Relationship == RelationProcessorCore)
						s_cores.push_back(static_cast<u64>(e.ProcessorMask));
		}
		if (s_cores.empty())
			for (u32 i = 0; i + 1 < utils::get_thread_count(); i += 2)
				s_cores.push_back(u64{3} << i);
	}

	u64 all = 0;
	for (const u64 c : s_cores)
		all |= c;

	const u32 reserve = mode >= 2 ? 2 : mode ? 1 : 0;

	if (mode != s_mode)
	{
		sys_log.always()("UWP: CPU placement %u: %s", mode, mode == 1 ? "the busiest SPU thread gets a core of its own" : mode >= 2 ? "the two busiest emulator threads get a core each" : "off (Windows places all threads)");
		s_mode = mode;
		s_owner.clear();
		s_tick = 0;
	}

	if (!reserve && !s_applied)
		return;

	// Every 2 s
	if (s_tick++ % 2)
		return;

	const auto narrow_text = [](const wchar_t* w) { std::string t; for (; w && *w && t.size() < 64; w++) t += *w < 0x7f ? static_cast<char>(*w) : '?'; return t; };

	struct entry { DWORD tid; HANDLE h; u64 used; bool candidate; std::string name; };
	std::vector<entry> threads;
	std::map<DWORD, u64> now_times;
	const auto ft = [](const FILETIME& t) { return (u64{t.dwHighDateTime} << 32 | t.dwLowDateTime) / 10; };

	for (HANDLE cur = nullptr, next = nullptr;; cur = next)
	{
		const LONG status = next_thread(GetCurrentProcess(), cur, THREAD_QUERY_INFORMATION | THREAD_SET_INFORMATION, 0, 0, &next);
		if (status < 0)
			break;
		FILETIME c, e, k, u;
		const DWORD tid = GetThreadId(next);
		u64 used = 0;
		if (GetThreadTimes(next, &c, &e, &k, &u))
		{
			const u64 t = ft(k) + ft(u);
			now_times[tid] = t;
			if (const auto it = s_prev.find(tid); it != s_prev.end() && t >= it->second)
				used = t - it->second;
		}
		std::string name;
		if (PWSTR d = nullptr; get_desc && SUCCEEDED(get_desc(next, &d)) && d)
			name = narrow_text(d), LocalFree(d);
		const bool candidate = mode == 1 ? name.starts_with("SPU[") : name.starts_with("SPU[") || name.starts_with("PPU[") || name == "rsx::thread";
		threads.push_back({tid, next, used, candidate, std::move(name)});
	}
	s_prev = std::move(now_times);

	std::string text;
	if (!reserve)
	{
		for (auto& t : threads)
			set_affinity(t.h, static_cast<DWORD_PTR>(all));
		s_applied = false, s_owner.clear();
		text = "all threads on all CPUs again";
	}
	else
	{
		// Rank the candidates; keep an owner unless another one is at least 10% busier
		std::vector<entry*> ranked;
		for (auto& t : threads)
			if (t.candidate)
				ranked.push_back(&t);
		std::sort(ranked.begin(), ranked.end(), [](const entry* a, const entry* b) { return a->used > b->used; });

		std::vector<DWORD> owners;
		for (usz i = 0; i < ranked.size() && owners.size() < reserve; i++)
		{
			entry* best = ranked[i];
			if (std::find(owners.begin(), owners.end(), best->tid) != owners.end())
				continue;
			// Hysteresis: the old owner of this slot stays if it is within 10% of the new one
			if (owners.size() < s_owner.size())
			{
				const DWORD old = s_owner[owners.size()];
				const auto it = std::find_if(threads.begin(), threads.end(), [&](const entry& t) { return t.tid == old; });
				if (it != threads.end() && std::find(owners.begin(), owners.end(), old) == owners.end() && it->used * 11 >= best->used * 10)
					best = &*it;
			}
			owners.push_back(best->tid);
		}

		u64 reserved_mask = 0;
		for (usz i = 0; i < owners.size() && i < s_cores.size() - 1; i++)
			reserved_mask |= s_cores[s_cores.size() - 1 - i];

		const bool changed = owners != s_owner;
		s_owner = owners;
		const f64 span_us = 2'000'000.;

		for (auto& t : threads)
		{
			const auto pos = std::find(owners.begin(), owners.end(), t.tid);
			const usz i = pos - owners.begin();
			const u64 mask = pos != owners.end() && i < s_cores.size() - 1 ? s_cores[s_cores.size() - 1 - i] : all & ~reserved_mask;
			set_affinity(t.h, static_cast<DWORD_PTR>(mask ? mask : all));
			if (pos != owners.end())
				fmt::append(text, "%s%s (%.0f%%) on CPUs 0x%x", text.empty() ? "" : ", ", t.name, 100. * t.used / span_us, mask);
		}
		s_applied = true;
		if (!changed)
			text.clear();
		else
			fmt::append(text, "; the other %u threads on CPUs 0x%x", ::size32(threads) - ::size32(owners), all & ~reserved_mask);
	}

	for (auto& t : threads)
		CloseHandle(t.h);

	if (!text.empty())
		sys_log.always()("UWP: CPU placement: %s", text);
}

// ---- Host profiler (LocalState/host_prof, read every second by uwp_main.cpp; test runs) ----
// Twisted Metal (12-16): per ~90 ms frame the SPU threads use ~380 ms of host CPU, so the frame is bound by host CPU in
// the SPU threads, but the guest-side sampler cannot say where in the emulator that time goes. A thread samples, about
// every 1-2 ms, the instruction pointer of every SPU thread, the PPU main thread and the RSX thread (SuspendThread,
// GetThreadContext, ResumeThread; nothing else happens while a thread is stopped) and sorts it into: JIT code (for SPU
// threads split by the guest PC: SPURS kernel and policy modules below LS 0x3000, job/task code above), RPCS3's own code
// (by address relative to the exe, resolved on the PC with the build's rpcs3_uwp.pdb), a wait in a system call, other
// system code by DLL. Every 10 s: "UWP host prof" lines; all exe addresses go to LocalState/host_prof_out.txt.
extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace
{
	atomic_t<bool> s_prof_on{false}, s_prof_running{false};

	struct prof_class
	{
		u64 samples = 0;
		std::map<std::string, u64> kinds;
		std::map<u32, u64> rvas; // exe address / 64
		std::map<std::pair<std::string, u32>, u64> outside; // RSX thread: system function, and the exe address / 16 that called it
		std::map<std::pair<u32, u32>, u64> inside; // RSX thread: exe address / 64, caller / 16
		std::map<std::pair<u32, u64>, u64> spu_code; // JIT job/task samples by guest LS page and that page's content hash
	};

	std::mutex s_prof_mutex;
	prof_class s_prof[4]; // SPU threads, PPU main thread, RSX thread, PPU compile workers

	// "win32u.dll!NtGdiDdDDIxxx": the exported function that starts nearest before the address
	std::string prof_export_name(u64 rip, const std::string& file)
	{
		MEMORY_BASIC_INFORMATION mem{};
		if (!VirtualQuery(reinterpret_cast<void*>(rip), &mem, sizeof(mem)) || mem.Type != MEM_IMAGE)
			return file;
		const u8* base = static_cast<const u8*>(mem.AllocationBase);
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
		const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
		if (!dir.VirtualAddress || !dir.Size)
			return file;
		const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
		const auto* names = reinterpret_cast<const DWORD*>(base + exp->AddressOfNames);
		const auto* ords = reinterpret_cast<const WORD*>(base + exp->AddressOfNameOrdinals);
		const auto* funcs = reinterpret_cast<const DWORD*>(base + exp->AddressOfFunctions);
		const u32 rva = static_cast<u32>(rip - reinterpret_cast<u64>(base));
		u32 best = 0;
		const char* name = nullptr;
		for (u32 i = 0; i < exp->NumberOfNames; i++)
			if (const u32 at = funcs[ords[i]]; at <= rva && at >= best)
				best = at, name = reinterpret_cast<const char*>(base + names[i]);
		// Far from the export: a function without a name
		return name && rva - best < 0x400 ? file + "!" + name : file;
	}

	void prof_loop()
	{
		using next_fn = LONG(NTAPI*)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, PHANDLE);
		using desc_fn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
		using susp_fn = DWORD(WINAPI*)(HANDLE);
		using ctx_fn = BOOL(WINAPI*)(HANDLE, LPCONTEXT);
		using file_fn = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);
		static const auto next_thread = reinterpret_cast<next_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtGetNextThread"));
		static const auto get_desc = reinterpret_cast<desc_fn>(uwp_lazy_lookup(L"kernel32.dll", "GetThreadDescription"));
		static const auto suspend = reinterpret_cast<susp_fn>(uwp_lazy_lookup(L"kernel32.dll", "SuspendThread"));
		static const auto resume = reinterpret_cast<susp_fn>(uwp_lazy_lookup(L"kernel32.dll", "ResumeThread"));
		static const auto get_ctx = reinterpret_cast<ctx_fn>(uwp_lazy_lookup(L"kernel32.dll", "GetThreadContext"));
		static const auto get_file = reinterpret_cast<file_fn>(uwp_lazy_lookup(L"kernel32.dll", "GetModuleFileNameW"));

		if (!next_thread || !suspend || !resume || !get_ctx)
		{
			sys_log.always()("UWP host prof: not possible on this device (thread functions missing)");
			s_prof_running = false;
			return;
		}

		const u64 exe_base = reinterpret_cast<u64>(&__ImageBase);
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(exe_base + __ImageBase.e_lfanew);
		const u64 exe_size = nt->OptionalHeader.SizeOfImage;
		sys_log.always()("UWP host prof: on; exe base %p, size 0x%x, time stamp 0x%x (match it with rpcs3_uwp.pdb of the same build)", reinterpret_cast<void*>(exe_base), exe_size, nt->FileHeader.TimeDateStamp);

		struct target { HANDLE h; DWORD tid; u32 cls; };
		std::vector<target> targets;
		std::map<u64, std::string> regions; // 64 KB region -> what is there
		u64 last_refresh = 0;

		const auto narrow_text = [](const wchar_t* w) { std::string t; for (; w && *w && t.size() < 64; w++) t += *w < 0x7f ? static_cast<char>(*w) : '?'; return t; };

		const auto region_of = [&](u64 rip) -> const std::string&
		{
			auto [it, added] = regions.try_emplace(rip >> 16);
			if (added)
			{
				MEMORY_BASIC_INFORMATION mem{};
				if (!VirtualQuery(reinterpret_cast<void*>(rip), &mem, sizeof(mem)))
					it->second = "unknown";
				else if (mem.Type == MEM_IMAGE)
				{
					wchar_t path[MAX_PATH]{};
					if (get_file)
						get_file(static_cast<HMODULE>(mem.AllocationBase), path, MAX_PATH);
					const wchar_t* file = wcsrchr(path, L'\\');
					it->second = narrow_text(file ? file + 1 : path);
				}
				else
					it->second = (mem.Protect & 0xf0) ? "JIT" : "data?";
			}
			return it->second;
		};

		while (s_prof_on && !Emu.IsStopped())
		{
			const u64 now = get_system_time();

			// Every second: the threads to sample, by name
			if (now - last_refresh >= 1'000'000)
			{
				last_refresh = now;
				for (auto& t : targets)
					CloseHandle(t.h);
				targets.clear();
				for (HANDLE cur = nullptr, next = nullptr;; cur = next)
				{
					if (next_thread(GetCurrentProcess(), cur, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, 0, 0, &next) < 0)
						break;
					std::string name;
					if (PWSTR d = nullptr; get_desc && SUCCEEDED(get_desc(next, &d)) && d)
						name = narrow_text(d), LocalFree(d);
					const int cls = name.starts_with("SPU[") ? 0 : name.starts_with("PPU[0x1000000]") ? 1 : name == "rsx::thread" ? 2 : name.starts_with("PPUW.") ? 3 : -1;
					if (cls >= 0)
					{
						HANDLE dup = nullptr;
						DuplicateHandle(GetCurrentProcess(), next, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS);
						if (dup)
							targets.push_back({dup, GetThreadId(next), static_cast<u32>(cls)});
					}
				}
			}

			// SPU guest PCs by host thread id (read without stopping anything; a little stale is fine)
			std::map<DWORD, std::pair<u32, bool>> spu_pc;
			std::map<DWORD, u64> spu_page; // FNV hash of the 256 bytes of LS at the PC's page (as tm_dump, to name the job program)
			if (Emu.IsRunning() && g_fxo->is_init<id_manager::id_map<named_thread<spu_thread>>>())
				idm::select<named_thread<spu_thread>>([&](u32, named_thread<spu_thread>& spu)
				{
					const DWORD tid = static_cast<DWORD>(thread_ctrl::get_native_id(spu));
					const u32 pc = spu.pc;
					spu_pc[tid] = {pc, !!(spu.state & cpu_flag::wait)};
					if (spu.ls && s_prof_on)
					{
						const u32 page = pc & 0x3ff00;
						u64 hash = 0xcbf29ce484222325ull ^ page;
						for (u32 i = 0; i < 256; i += 8)
							hash = (hash ^ *reinterpret_cast<const u64*>(spu.ls + page + i)) * 0x100000001b3ull;
						spu_page[tid] = hash;
					}
				});

			std::lock_guard lock(s_prof_mutex);
			for (const auto& t : targets)
			{
				CONTEXT ctx{};
				ctx.ContextFlags = t.cls >= 2 ? CONTEXT_CONTROL | CONTEXT_INTEGER : CONTEXT_CONTROL;
				if (suspend(t.h) == static_cast<DWORD>(-1))
					continue;
				const BOOL ok = get_ctx(t.h, &ctx);
				// RSX thread outside the exe: a copy of the top of its stack, to find our function that made the call.
				// No heap use while the thread is stopped (it may hold the heap lock).
				alignas(16) static u64 stack[6144];
				usz stack_n = 0;
				if (ok && t.cls >= 2)
				{
					MEMORY_BASIC_INFORMATION mem{};
					if (VirtualQuery(reinterpret_cast<void*>(ctx.Rsp), &mem, sizeof(mem)) && mem.State == MEM_COMMIT)
					{
						stack_n = std::min<usz>(std::size(stack), (reinterpret_cast<u64>(mem.BaseAddress) + mem.RegionSize - ctx.Rsp) / 8);
						std::memcpy(stack, reinterpret_cast<const void*>(ctx.Rsp), stack_n * 8);
					}
				}
				resume(t.h);
				if (!ok)
					continue;

				auto& pc = s_prof[t.cls];
				pc.samples++;
				const u64 rip = ctx.Rip;

				// The function of ours that made the call: the copied stack is walked with the modules' unwind tables. (The
				// first address on it that looks like a return address was often a leftover of an earlier call.)
				const auto caller_of = [&]() -> u32
				{
					using lookup_fn = PRUNTIME_FUNCTION(NTAPI*)(DWORD64, PDWORD64, void*);
					using unwind_fn = void*(NTAPI*)(DWORD, DWORD64, DWORD64, PRUNTIME_FUNCTION, PCONTEXT, void**, PDWORD64, void*);
					static const auto lookup = reinterpret_cast<lookup_fn>(uwp_lazy_lookup(L"ntdll.dll", "RtlLookupFunctionEntry"));
					static const auto unwind = reinterpret_cast<unwind_fn>(uwp_lazy_lookup(L"ntdll.dll", "RtlVirtualUnwind"));
					if (!lookup || !unwind || !stack_n)
						return 0;

					const u64 real = ctx.Rsp, copy = reinterpret_cast<u64>(+stack), size = stack_n * 8;
					CONTEXT walk = ctx;
					walk.Rsp = copy;
					for (u32 i = 0; i < 48; i++)
					{
						for (DWORD64* reg : {&walk.Rbp, &walk.Rbx, &walk.Rsi, &walk.Rdi, &walk.R12, &walk.R13, &walk.R14, &walk.R15})
							if (*reg - real < size)
								*reg = *reg - real + copy; // may be the frame pointer
						if (walk.Rsp - copy >= size - 512)
							return 0;
						DWORD64 base = 0, frame = 0;
						void* data = nullptr;
						if (const auto fn = lookup(walk.Rip, &base, nullptr))
							unwind(0, base, walk.Rip, fn, &walk, &data, &frame, nullptr);
						else
							walk.Rip = *reinterpret_cast<const u64*>(walk.Rsp), walk.Rsp += 8;
						if (walk.Rip - exe_base < exe_size)
							return static_cast<u32>((walk.Rip - exe_base) >> 4);
						if (walk.Rip < 0x10000)
							return 0;
					}
					return 0;
				};

				if (rip - exe_base < exe_size)
				{
					if (t.cls >= 2 && pc.inside.size() < 20000)
						pc.inside[{static_cast<u32>((rip - exe_base) >> 6), caller_of()}]++;
					pc.kinds["RPCS3 code"]++;
					pc.rvas[static_cast<u32>((rip - exe_base) >> 6)]++;
					continue;
				}

				const std::string& where = region_of(rip);
				if (t.cls >= 2)
				{
					const u32 caller = caller_of();
					const std::string from = where.starts_with("win32u") || where.starts_with("ntdll") || where.starts_with("KERNELBASE") ? prof_export_name(rip, where) : where;
					if (pc.outside.size() < 4096)
						pc.outside[{from, caller}]++;
				}
				if (where == "JIT")
				{
					if (t.cls == 0)
					{
						const auto it = spu_pc.find(t.tid);
						pc.kinds[it == spu_pc.end() ? "JIT (SPU unknown)" : it->second.first < 0x3000 ? "JIT SPURS kernel/policy" : "JIT job/task code"]++;
						if (it != spu_pc.end() && pc.spu_code.size() < 4096)
							pc.spu_code[{it->second.first & 0x3ff00, spu_page[t.tid]}]++;
					}
					else
						pc.kinds["JIT"]++;
					continue;
				}

				// In a system call (syscall instruction just before): almost always a wait
				const auto* code = reinterpret_cast<const u8*>(rip);
				if (where.starts_with("ntdll") && rip >= 2 && code[-2] == 0x0f && code[-1] == 0x05)
					pc.kinds["system call (waiting)"]++;
				else
					pc.kinds[where]++;
			}

			Sleep(1);
		}

		for (auto& t : targets)
			CloseHandle(t.h);
		s_prof_running = false;
	}
}

// uwp_main.cpp, every second
void uwp_host_prof_tick(bool on)
{
	s_prof_on = on;
	if (on && !s_prof_running && !Emu.IsStopped())
	{
		s_prof_running = true;
		std::thread(prof_loop).detach();
	}
}

// Every 10 s (uwp_main.cpp, also without handoff_stats)
void uwp_host_prof_report()
{
	static constexpr const char* names[4] = {"SPU threads", "PPU main thread", "RSX thread", "PPU compile workers"};
	std::string file;
	const u64 exe_base = reinterpret_cast<u64>(&__ImageBase);
	const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(exe_base + __ImageBase.e_lfanew);
	{
		std::lock_guard lock(s_prof_mutex);
		for (u32 c = 0; c < 4; c++)
		{
			auto& pc = s_prof[c];
			if (!pc.samples)
				continue;
			const f64 n = static_cast<f64>(pc.samples);
			std::vector<std::pair<u64, std::string>> kinds;
			for (const auto& [k, v] : pc.kinds)
				kinds.emplace_back(v, k);
			std::sort(kinds.rbegin(), kinds.rend());
			std::vector<std::pair<u64, u32>> rvas;
			for (const auto& [k, v] : pc.rvas)
				rvas.emplace_back(v, k);
			std::sort(rvas.rbegin(), rvas.rend());

			std::string text;
			for (const auto& [v, k] : kinds)
				fmt::append(text, " %s %.1f%%;", k, 100. * v / n);
			text += " | top RPCS3 code (exe offsets):";
			for (usz i = 0; i < rvas.size() && i < 15; i++)
				fmt::append(text, " 0x%x %.1f%%", rvas[i].second << 6, 100. * rvas[i].first / n);
			if (!pc.spu_code.empty())
			{
				std::vector<std::pair<u64, std::pair<u32, u64>>> code;
				for (const auto& [k, v] : pc.spu_code)
					code.emplace_back(v, k);
				std::sort(code.rbegin(), code.rend());
				text += " | top SPU code in JIT (guest LS page, page hash):";
				for (usz i = 0; i < code.size() && i < 20; i++)
					fmt::append(text, " 0x%05x/%016x %.1f%%", code[i].second.first, code[i].second.second, 100. * code[i].first / n);
				for (usz i = 0; i < code.size() && i < 400; i++)
					fmt::append(file, "spu 0x%05x %016x %u\n", code[i].second.first, code[i].second.second, code[i].first);
			}
			sys_log.always()("UWP host prof %s (%u samples):%s", names[c], pc.samples, text);

			fmt::append(file, "== %s, %u samples, exe time stamp 0x%x\n", names[c], pc.samples, nt->FileHeader.TimeDateStamp);
			for (const auto& [v, k] : kinds)
				fmt::append(file, "kind %s %u\n", k, v);
			for (const auto& [k, v] : pc.inside)
				fmt::append(file, "in 0x%x 0x%x %u\n", k.first << 6, k.second << 4, v);
			for (const auto& [k, v] : pc.outside)
				fmt::append(file, "out %s 0x%x %u\n", k.first, k.second << 4, v);
			for (usz i = 0; i < rvas.size() && i < 1500; i++)
				fmt::append(file, "rva 0x%x %u\n", rvas[i].second << 6, rvas[i].first);
			pc = {};
		}
	}
	if (!file.empty())
		if (fs::file f{g_uwp_chain_dir + "host_prof_out.txt", fs::write + fs::create + fs::append})
			f.write(file + "\n");
}
