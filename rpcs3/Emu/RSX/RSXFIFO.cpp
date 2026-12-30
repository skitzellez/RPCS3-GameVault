#include "stdafx.h"

#include "Emu/System.h"
#include "RSXFIFO.h"
#include "RSXThread.h"
#include "Capture/rsx_capture.h"
#include "Core/RSXReservationLock.hpp"
#include "Emu/Memory/vm_reservation.h"
#include "Emu/Cell/lv2/sys_rsx.h"
#include "NV47/HW/context.h"

#include "util/asm.hpp"

#include <thread>

using spu_rdata_t = std::byte[128];

extern void mov_rdata(spu_rdata_t& _dst, const spu_rdata_t& _src);
extern bool cmp_rdata(const spu_rdata_t& _lhs, const spu_rdata_t& _rhs);

namespace rsx
{
#ifdef RPCS3_UWP
	// Blocks reached by CALL, for desync reports: was the block fine in earlier frames?
	struct uwp_call_note
	{
		u32 addr, word, old_word, count, before, last_frame, first_frame;
	};
	static uwp_call_note s_uwp_calls[1024]{};
#endif

	// How GET is reported while copied lines are left (test runs: LocalState/fifo_get_ahead holds the digit)
	// 0: per game: 1, or 3 for the games that need it (FIFO_control::FIFO_control)
	// 4: PUT once everything up to PUT is copied or the RSX waits on a semaphore, else where the reader is
	// 1: always the end of the copied lines | 2: that, but not when the copy stopped at PUT | 3: always where the reader is
	atomic_t<int> g_uwp_fifo_get_ahead = 0;

	namespace FIFO
	{
		FIFO_control::FIFO_control(::rsx::thread* pctrl)
		{
			m_thread = pctrl;
			m_ctrl = pctrl->ctrl;
			m_iotable = &pctrl->iomap_table;
#ifdef RPCS3_UWP
			// Earth Defense Force 2025 laps the reader with GET ahead, see sync_get
			const std::string id = Emu.GetTitleID();
			m_uwp_get_mode = id == "BLUS31160" || id == "BLES01832" || id == "BLJS10209" || id.starts_with("NPEB01336") || id.starts_with("NPUB31162") ? 3 : 1;
#endif
		}

		u32 FIFO_control::translate_address(u32 address) const
		{
			if (m_thread->get_context()->fw.is_fifo_rsx_local)
			{
				if (address >= m_thread->local_mem_size)
				{
					return umax;
				}

				return rsx::constants::local_mem_base + address;
			}

			return m_iotable->get_addr(address);
		}

		void FIFO_control::sync_get() const
		{
#ifdef RPCS3_UWP
			// GET is where the reader really is, not the end of the lines it has copied. With GET up to 1 KB ahead, in the
			// next segment, the game thought that this segment was free, went once around its command ring while a slow
			// draw was running here, and put the new PUT inside the lines that were still being read. The reader met PUT,
			// saw "nothing left" and dropped a whole ring of commands: Earth Defense Force 2025 then waited for ever for
			// a label from them. LocalState/fifo_get_ahead brings the old way back (test runs).
			// Harry Potter 7 needs the other half: GET == PUT as soon as everything up to PUT was fetched, else its next
			// commands go to the wrong place and the RSX calls a block that was never written (19606). Such a game may
			// reuse the memory at once, so the word at the old PUT is taken as soon as PUT moves (uwp_take_tail).
			const int forced = g_uwp_fifo_get_ahead;
			const int mode = forced ? forced : m_uwp_get_mode;
			const bool ahead = mode == 1 || (mode != 3 && m_uwp_waited) || (mode == 4 && m_uwp_fill_at_put) || (mode == 2 && !m_uwp_fill_at_put);

			if (ahead && m_cache_size && m_fifo_pos - m_cache_addr <= m_cache_size)
#else
			if (m_fifo_pos - m_cache_addr <= m_cache_size)
#endif
			{
				// Atomic FIFO only path
				m_ctrl->get.release(m_cache_addr + m_cache_size);
			}
			else
			{
				m_ctrl->get.release(m_fifo_pos);
			}
		}

#ifdef RPCS3_UWP
		void FIFO_control::uwp_sync_get_for_wait()
		{
			m_uwp_waited = m_cache_size != 0;
			sync_get();
		}

		void FIFO_control::uwp_sync_get_for_label()
		{
			if (g_uwp_fifo_get_ahead == 4 && !(m_uwp_fill_at_put && m_cache_size))
			{
				// The word after the one that releases the label (m_fifo_pos is still on that one)
				m_ctrl->get.release(m_fifo_pos + 4);
			}
		}

		// PUT was E when the lines were copied, and GET says that everything up to E was read. Real hardware takes the JUMP
		// at E within a microsecond of PUT moving on, even while the RSX is busy; a game may overwrite it right after
		// (Resistance 3, upstream 20055). So it is kept from the first time PUT is seen to have moved.
		void FIFO_control::uwp_take_tail()
		{
			m_uwp_tail_looked = true;

			if (const u32 ea = translate_address(m_uwp_put_end); ea != umax)
			{
				if (const u32 cmd = vm::read32(ea); cmd & RSX_METHOD_NON_METHOD_CMD_MASK)
				{
					m_uwp_tail = cmd;
				}
			}
		}

		void FIFO_control::uwp_poll_put()
		{
			if (m_uwp_fill_at_put && !m_uwp_tail_looked && m_cache_size && read_put<false>() != m_uwp_put_end)
			{
				uwp_take_tail();
			}
		}
#endif

		void FIFO_control::restore_state(u32 cmd, u32 count, u32 position)
		{
			m_cmd = cmd;
			m_command_inc = ((m_cmd & RSX_METHOD_NON_INCREMENT_CMD_MASK) == RSX_METHOD_NON_INCREMENT_CMD) ? 0 : 4;
			m_remaining_commands = count;
			m_fifo_pos = position - (count ? 4 : 0);
			m_args_ptr = translate_address(m_fifo_pos);
			m_command_reg = (m_cmd & 0xffff) + m_command_inc * (((m_cmd >> 18) - count) & 0x7ff) - m_command_inc;
			m_next_cmd_entry = position + m_remaining_commands * 4;
#ifdef RPCS3_UWP
			m_uwp_packet_start = 0; // unknown: no rollback point until the next packet
#endif
		}

		void FIFO_control::set_channel(RsxDmaControl* ctrl)
		{
			invalidate_cache();

			m_ctrl = ctrl;
			m_memwatch_addr = 0;
			m_memwatch_cmp = 0;
			m_remaining_commands = 0;
		}

		void FIFO_control::inc_get(bool wait)
		{
			m_fifo_pos += 4;

			if (!m_cache_size && wait && read_put<false>() == m_fifo_pos)
			{
				// NOTE: Only supposed to be invoked to wait for a single arg on command[0] (4 bytes)
				// Wait for put to allow us to proceed execution
				sync_get();
				invalidate_cache();

				// NOTE: lv2 waits for a freed context to go away, which only happens once this command returns
				while (read_put() == m_fifo_pos && !Emu.IsStopped() && !m_thread->get_context()->fw.free_requested)
				{
					m_thread->cpu_wait({});
				}
			}
		}

		template <bool Full>
		inline u32 FIFO_control::read_put() const
		{
			if constexpr (!Full)
			{
				return m_ctrl->put & ~3;
			}
			else
			{
				if (u32 put = m_ctrl->put; (put & 3) == 0) [[likely]]
				{
					return put;
				}

				return m_ctrl->put.and_fetch(~3);
			}
		}

#ifdef RPCS3_UWP
		// Everything up to PUT is read. GET was set to the end of the cached lines when they were filled (sync_get), which
		// is past PUT when the game set PUT inside them afterwards. The game then waited for GET == PUT for ever: Earth
		// Defense Force 2025 stood still on a loading screen with get=0xa8000 put=0xa7fe0.
		void FIFO_control::uwp_get_at_put(u32 addr) const
		{
			if (const u32 get = m_ctrl->get; get != addr)
			{
				m_ctrl->get.release(addr);

				if (static atomic_t<u32> s_n{0}; get > addr && s_n++ < 20)
					rsx_log.warning("UWP FIFO: GET was past PUT (0x%x, PUT 0x%x), set back", get, addr);
			}
		}
#endif

		std::pair<bool, u32> FIFO_control::fetch_u32(u32 addr)
		{
#ifdef RPCS3_UWP
			// Game Vault 12-12: PUT is checked for cached words too, not only when the cache is refilled. Ridge Racer 7
			// moved PUT back (to 0x10a13bc) while the RSX waited in a SEMAPHORE_ACQUIRE; the cache filled before
			// the wait still held the zeros after it, so the reader went past PUT and, never meeting it again,
			// read 1,030,929 zero words as NOPs up to 0x1490000 (vertex data: "possible desync", black screen).
			if (addr - m_cache_addr < m_cache_size)
			{
				const u32 put = read_put();

				if (addr == put)
				{
					m_cache_size = 0;
					m_uwp_fill_at_put = false;
					m_uwp_tail = 0;
					uwp_get_at_put(addr);
					return {false, FIFO_EMPTY};
				}

				if (m_uwp_fill_at_put && !m_uwp_tail_looked && put != m_uwp_put_end)
				{
					uwp_take_tail();
				}
			}
#endif
			if (addr - m_cache_addr >= m_cache_size)
			{
				const u32 put = read_put();

				if (put == addr)
				{
#ifdef RPCS3_UWP
					uwp_get_at_put(addr);
#endif
					return {false, FIFO_EMPTY};
				}

#ifdef RPCS3_UWP
				m_uwp_waited = false;
				m_uwp_fill_at_put = false;

				if (const u32 tail = std::exchange(m_uwp_tail, 0); tail && addr == m_uwp_put_end && addr == m_next_cmd_entry)
				{
					m_cache_addr = addr;
					m_cache_size = 4;
					return {true, tail};
				}
#endif
				m_cache_addr = addr & -128;

				const u32 addr1 = translate_address(m_cache_addr);

				if (addr1 == umax)
				{
					m_cache_size = 0;
					return {false, FIFO_ERROR};
				}

				if (addr == m_next_cmd_entry)
				{
					 if (u32 cmd = vm::read32(addr1 | (addr & 127)); cmd & RSX_METHOD_NON_METHOD_CMD_MASK)
					 {
					 	// FIFO control commands (including invalid)
					 	// No GET update here
					 	m_cache_addr = addr;
					 	m_cache_size = 4;
					 	return {true, cmd};
					 }
				}

				m_cache_size = std::min<u32>((put | 0x7f) - m_cache_addr, u32{sizeof(m_cache)} - 1) + 1;

				if (0x100000 - (m_cache_addr & 0xfffff) < m_cache_size)
				{
					// Check if memory layout changes in the next 1MB page boundary
					if ((addr1 >> 20) + 1 != (translate_address(m_cache_addr + 0x100000) >> 20))
					{
						// Trim cache as needed if memory layout changes
						m_cache_size = 0x100000 - (m_cache_addr & 0xfffff);
					}
				}

#ifdef RPCS3_UWP
				uwp_rsx_scope uwp_scope(uwp_phase_fifo_fetch);
				g_uwp_fifo.refills++;
#endif

				// Make mask of cache lines to fetch
				u8 to_fetch = static_cast<u8>((1u << (m_cache_size / 128)) - 1);

#ifdef RPCS3_UWP
				u32 partial_line = umax;
#endif

				if (addr < put && put < m_cache_addr + m_cache_size)
				{
					// Adjust to knownly-prepared FIFO buffer bounds
					m_cache_size = put - m_cache_addr;
#ifdef RPCS3_UWP
					m_uwp_fill_at_put = true;
					m_uwp_tail_looked = false;
					m_uwp_put_end = put;
#endif

#ifdef RPCS3_UWP
					// The line holding PUT is usually still being written past PUT by the game. Its bytes
					// below PUT are final, but the whole-line check below fails while the rest changes:
					// in Minecraft the RSX thread re-read it ~600k times (~100 ms, a frame drop every
					// second) and slowed the writer down by fighting over the line. Copy that line
					// plainly, and skip the line starting at PUT when PUT is line-aligned (all unused).
					if (g_uwp_fifo_partial_line)
					{
						const u32 lines = (m_cache_size + 127) / 128;
						to_fetch &= static_cast<u8>((1u << lines) - 1);

						if (m_cache_size % 128)
						{
							partial_line = lines - 1;
						}
					}
#endif
				}

				// Atomic FIFO debug options
				const bool force_cache_fill = g_cfg.core.rsx_fifo_accuracy == rsx_fifo_mode::atomic_ordered;
				const bool strict_fetch_ordering = g_cfg.core.rsx_fifo_accuracy >= rsx_fifo_mode::atomic_ordered;

				rsx::reservation_lock<true, 1> rsx_lock(addr1, m_cache_size, true);
				const auto src = vm::_ptr<spu_rdata_t>(addr1);

				u64 start_time = 0;
				u32 bytes_read = 0;
				int first_line = 0;

#ifdef RPCS3_UWP
				if (partial_line < 8)
				{
					mov_rdata(m_cache[partial_line], src[partial_line]);
					to_fetch &= ~(1u << partial_line);
					first_line = std::countr_zero<u32>(to_fetch);
				}
#endif

				u32 fifo_code_path = m_next_cmd_entry;
				ensure(m_next_cmd_entry >= m_fifo_pos && m_next_cmd_entry < m_fifo_pos + 8192);

				// Find the next set bit after every iteration
				for (int i = first_line; to_fetch; i = (std::countr_zero<u32>(std::rotl<u8>(to_fetch, 0 - i - 1)) + i + 1) % 8)
				{
					// If a reservation is being updated, try to load another
					const auto& res = vm::reservation_acquire(addr1 + i * 128);
					const u64 time0 = res;

					if (!(time0 & 127))
					{
						mov_rdata(m_cache[i], src[i]);

						if (time0 == res && cmp_rdata(m_cache[i], src[i]))
						{
							// The fetch of the cache line content has been successful, unset its bit
							to_fetch &= ~(1u << i);

							if ((to_fetch & ((1u << i) - 1)) == 0)
							{
								const u32 highest_clear = std::min<u32>(m_cache_size, to_fetch ? std::bit_width<u8>(to_fetch & ~(to_fetch - 1)) * 128 - 128 : bytes_read + 128);

								ensure(highest_clear <= 1024);

								const u32 high_addr = m_cache_addr + highest_clear;

								while (fifo_code_path < high_addr)
								{
									const auto cmd = read_from_ptr_unsafe<be_t<u32>>(+m_cache[0], fifo_code_path - m_cache_addr);

									if (cmd & RSX_METHOD_NON_METHOD_CMD_MASK) [[unlikely]]
									{
										// FIFO control commands (including invalid)
										fifo_code_path += 4;
										break;
									}

									const u32 count = (cmd >> 18) & 0x7ff;
									fifo_code_path += count * 4 + 4;
								}


								if (fifo_code_path < high_addr)
								{
									// Cache trimmed due to FIFO control command
									m_cache_size = std::max<u32>(fifo_code_path, addr + 4) - m_cache_addr;
									break;
								}
							}

							if (!to_fetch)
							{
								break;
							}

							bytes_read += 128;
#ifdef RPCS3_UWP
							g_uwp_fifo.refill_bytes += 128;
#endif
							continue;
						}
					}

#ifdef RPCS3_UWP
					g_uwp_fifo.retries++;
#endif

					if (!start_time)
					{
						if (bytes_read >= 256 && !force_cache_fill)
						{
							// Cut our losses if we have something to work with.
							// This is the first time falling out of the reservation loop above, so we have clean data with no holes.
							m_cache_size = bytes_read;
							break;
						}

						start_time = get_system_time();
					}

					auto now = get_system_time();
#ifdef RPCS3_UWP
					// A line still failing after 50 us is copied plainly, as Fast fetch does: on the Xbox
					// such lines stayed busy for ~100 ms at a time (600k re-reads, a visible frame drop).
					if (g_uwp_fifo_retry_cap && now - start_time >= 50u)
					{
						for (u32 j = 0; j < 8; j++)
						{
							if (to_fetch & (1u << j))
							{
								mov_rdata(m_cache[j], src[j]);
								g_uwp_fifo.forced++;
							}
						}

						to_fetch = 0;
						break;
					}
#endif
					if (now - start_time >= 50u)
					{
						if (m_thread->is_stopped())
						{
							return {};
						}

						m_thread->cpu_wait({});

						const auto then = std::exchange(now, get_system_time());
						start_time = now;
						m_thread->performance_counters.idle_time += now - then;
					}
					else
					{
#ifdef RPCS3_UWP
						uwp_rsx_scope uwp_spin(uwp_phase_fifo_spin);
						g_uwp_fifo.spins++;
#endif
						busy_wait(200);
					}

					if (strict_fetch_ordering)
					{
						i = (i - 1) % 8;
					}
				}

				// Update FIFO GET
				sync_get();
				atomic_fence_seq_cst();
			}

			ensure(addr < m_cache_addr + m_cache_size);
			const auto ret = read_from_ptr_unsafe<be_t<u32>>(+m_cache[0], addr - m_cache_addr);
			return {true, ret};
		}

#ifdef RPCS3_UWP
		std::string FIFO_control::uwp_describe() const
		{
			const u32 put = m_ctrl->put, get = m_ctrl->get;
			std::string out = fmt::format("pos=0x%x next=0x%x cmd=0x%08x remaining=%u cache=[0x%x +0x%x] put=0x%x get=0x%x",
				m_fifo_pos, m_next_cmd_entry, m_cmd, m_remaining_commands, m_cache_addr, m_cache_size, put, get);

			// 24 words from 64 bytes before the position: memory now, and the cached copy where it has one ('*' = differs)
			const u32 from = (m_fifo_pos & ~3u) - std::min<u32>(m_fifo_pos & ~3u, 64);
			out += "\n  words:";
			for (u32 a = from; a < from + 96; a += 4)
			{
				const u32 ea = translate_address(a);
				const u32 mem = ea == umax ? 0xdeadbeef : static_cast<u32>(vm::read32(ea));
				fmt::append(out, "%s%s%08x", a % 32 == from % 32 && a != from ? "\n         " : " ", a == m_fifo_pos ? ">" : "", mem);

				if (a - m_cache_addr < m_cache_size)
				{
					const u32 c = read_from_ptr_unsafe<be_t<u32>>(+m_cache[0], a - m_cache_addr);
					if (c != mem)
						fmt::append(out, "(*cache %08x)", c);
				}
			}

			return out;
		}
#endif

		std::string FIFO_control::uwp_history() const
		{
			std::string out = "last headers (addr:word[xN]):";
			const u32 n = std::min<u32>(m_uwp_hist_n, 32);
			for (u32 i = 0; i < n; i++)
			{
				const uwp_hdr& h = m_uwp_hist[(m_uwp_hist_n - n + i) % 32];
				fmt::append(out, "%s%x:%08x", i % 8 ? " " : "\n   ", h.pos, h.cmd);
				if (h.reps)
					fmt::append(out, "x%u", h.reps + 1);
			}
			return out;
		}

		void FIFO_control::set_get(u32 get, u32 spin_cmd)
		{
			invalidate_cache();

			m_thread->last_code_jump = m_fifo_pos;
			m_next_cmd_entry = get;
#ifdef RPCS3_UWP
			m_uwp_packet_start = get;
#endif

			if (spin_cmd && m_fifo_pos == get)
			{
				m_memwatch_addr = get;
				m_memwatch_cmp = spin_cmd;
				m_ctrl->get.release(get);
				return;
			}

			// Update ctrl registers
			m_ctrl->get.release(m_fifo_pos = get);
			m_remaining_commands = 0;
		}

		std::span<const u32> FIFO_control::get_current_arg_ptr(u32 length_in_words) const
		{
			if (!length_in_words)
			{
				// This means the caller is doing something stupid
				rsx_log.error("Invalid access to FIFO args data, requested length = 0");
				return {};
			}

			if (g_cfg.core.rsx_fifo_accuracy)
			{
				// Return a pointer to the cache storage with confined access
				const u32 cache_offset_in_words = (m_fifo_pos - m_cache_addr) / 4;
				const u32 cache_size_in_words = m_cache_size / 4;
				return {reinterpret_cast<const u32*>(&m_cache) + cache_offset_in_words, cache_size_in_words - cache_offset_in_words};
			}

			// Return a raw pointer to contiguous memory
			constexpr u32 _1M = 0x100000;
			const u32 size = length_in_words * sizeof(u32);
			const u32 from = translate_address(m_fifo_pos);

			for (u32 remaining = size, addr = m_fifo_pos, ptr = from; remaining > 0;)
			{
				const u32 next_block = utils::align(addr + 1, _1M);
				const u32 available = (next_block - addr);
				if (remaining <= available)
				{
					return { static_cast<const u32*>(vm::base(from)), length_in_words };
				}

				remaining -= available;
				const u32 next_ptr = translate_address(next_block);
				if (next_ptr != (ptr + available))
				{
					return { static_cast<const u32*>(vm::base(from)), (size - remaining) / sizeof(u32)};
				}

				ptr = next_ptr;
				addr = next_block;
			}

			fmt::throw_exception("Unreachable");
		}

		bool FIFO_control::read_unsafe(register_pair& data)
		{
			// Fast read with no processing, only safe inside a PACKET_BEGIN+count block
			if (m_remaining_commands)
			{
				bool ok{};
				u32 arg = 0;

				m_fifo_pos += 4;

				if (g_cfg.core.rsx_fifo_accuracy) [[ unlikely ]]
				{
					std::tie(ok, arg) = fetch_u32(m_fifo_pos);

					if (!ok)
					{
						if (arg == FIFO_ERROR)
						{
							m_thread->recover_fifo();
						}
						else
						{
							m_fifo_pos -= 4;
						}

						return false;
					}
				}
				else
				{
					if (m_fifo_pos == read_put<false>())
					{
						m_fifo_pos -= 4;
						return false;
					}

					m_args_ptr += 4;
					arg = vm::read32(m_args_ptr);
				}

				m_command_reg += m_command_inc;

				--m_remaining_commands;

				data.set(m_command_reg, arg);
				return true;
			}

			// Step from the packet's last argument to the next header. If a method moved GET instead
			// (invalid_method -> recover_fifo, or another set_get), the position already is the next
			// header: stepping again would land one word inside the next packet and fail the
			// m_next_cmd_entry check in fetch_u32 (Ridge Racer 7, Twisted Metal on Atomic FIFO).
			if (m_fifo_pos != m_next_cmd_entry)
			{
				m_fifo_pos += 4;
			}

			return false;
		}

		// Optimization for methods which can be batched together
		// Beware, can be easily misused
		bool FIFO_control::skip_methods(u32 count)
		{
			if (m_remaining_commands > count)
			{
				m_command_reg += m_command_inc * count;
				m_remaining_commands -= count;
				m_fifo_pos += 4 * count;
				m_args_ptr += 4 * count;
				return true;
			}

			m_fifo_pos += 4 * m_remaining_commands;
			m_remaining_commands = 0;
			return false;
		}

		void FIFO_control::abort()
		{
			m_remaining_commands = 0;
		}

		void FIFO_control::read(register_pair& data)
		{
			if (m_remaining_commands)
			{
				// Previous block aborted to wait for PUT pointer
				if (!read_unsafe(data))
				{
					// failed reads leave data unchanged
					data.reg = FIFO_EMPTY;
				}

				return;
			}

			if (m_memwatch_addr)
			{
				if (m_fifo_pos == m_memwatch_addr)
				{
					if (const u32 addr = translate_address(m_memwatch_addr); addr + 1)
					{
						if (vm::read32(addr) == m_memwatch_cmp)
						{
							// Still spinning in place
							data.reg = FIFO_EMPTY;
							return;
						}
					}
				}

				m_memwatch_addr = 0;
				m_memwatch_cmp = 0;
			}

			if (!g_cfg.core.rsx_fifo_accuracy) [[ likely ]]
			{
				const u32 put = read_put();

				if (put == m_fifo_pos)
				{
					// Nothing to do
					data.reg = FIFO_EMPTY;
					return;
				}

				if (const u32 addr = translate_address(m_fifo_pos); addr + 1)
				{
					m_cmd = vm::read32(addr);
				}
				else
				{
					data.reg = FIFO_ERROR;
					return;
				}
			}
			else
			{
				if (auto [ok, arg] = fetch_u32(m_fifo_pos); ok)
				{
					m_cmd = arg;
				}
				else
				{
					data.reg = arg;
					return;
				}
			}

#ifdef RPCS3_UWP
			if (m_uwp_hist_n)
			{
				uwp_hdr& last = m_uwp_hist[(m_uwp_hist_n - 1) % 32];
				if (last.cmd == m_cmd && m_fifo_pos == last.pos + 4 * (last.reps + 1) + 4 * ((last.cmd >> 18) & 0x7ff) * (last.reps + 1))
					last.reps++;
				else
					m_uwp_hist[m_uwp_hist_n++ % 32] = {m_fifo_pos, m_cmd, 0};
			}
			else
				m_uwp_hist[m_uwp_hist_n++ % 32] = {m_fifo_pos, m_cmd, 0};
#endif
			if (m_cmd & RSX_METHOD_NON_METHOD_CMD_MASK) [[unlikely]]
			{
				m_next_cmd_entry = umax;

				if ((m_cmd & RSX_METHOD_OLD_JUMP_CMD_MASK) == RSX_METHOD_OLD_JUMP_CMD ||
					(m_cmd & RSX_METHOD_NEW_JUMP_CMD_MASK) == RSX_METHOD_NEW_JUMP_CMD ||
					(m_cmd & RSX_METHOD_CALL_CMD_MASK) == RSX_METHOD_CALL_CMD ||
					(m_cmd & RSX_METHOD_RETURN_MASK) == RSX_METHOD_RETURN_CMD)
				{
					// Flow control, stop reading
					data.reg = m_cmd;
					return;
				}

				// Malformed command, optional recovery
				data.reg = FIFO_ERROR;
				return;
			}

			ensure(!m_remaining_commands);
			const u32 count = (m_cmd >> 18) & 0x7ff;

#ifdef RPCS3_UWP
			m_uwp_packet_start = m_fifo_pos;
#endif
			m_next_cmd_entry = m_fifo_pos + count * 4 + 4;

			if (!count)
			{
				m_fifo_pos += 4;
				sync_get();
				data.reg = FIFO_NOP;
				return;
			}

			if (count > 1)
			{
				// Set up readback parameters
				m_command_reg = m_cmd & 0xfffc;
				m_command_inc = ((m_cmd & RSX_METHOD_NON_INCREMENT_CMD_MASK) == RSX_METHOD_NON_INCREMENT_CMD) ? 0 : 4;
				m_remaining_commands = count - 1;
			}

			if (g_cfg.core.rsx_fifo_accuracy)
			{
				m_fifo_pos += 4;

				auto [ok, arg] = fetch_u32(m_fifo_pos);

				if (!ok)
				{
					// Optional recovery
					if (arg == FIFO_ERROR)
					{
						data.reg = FIFO_ERROR;
					}
					else
					{
						// Rewind to the header so read_unsafe() resumes from the first argument
						// (it pre-increments both the FIFO position and the method register)
						data.reg = FIFO_EMPTY;
						m_fifo_pos -= 4;
						m_command_inc = ((m_cmd & RSX_METHOD_NON_INCREMENT_CMD_MASK) == RSX_METHOD_NON_INCREMENT_CMD) ? 0 : 4;
						m_command_reg = (m_cmd & 0xfffc) - m_command_inc;
						m_remaining_commands++;
					}

					return;
				}

				data.set(m_cmd & 0xfffc, arg);
				return;
			}

			inc_get(true); // Wait for data block to become available

			// Validate the args ptr if the command attempts to read from it
			m_args_ptr = translate_address(m_fifo_pos);
			if (m_args_ptr == umax) [[unlikely]]
			{
				// Optional recovery
				data.reg = FIFO_ERROR;
				return;
			}

			data.set(m_cmd & 0xfffc, vm::read32(m_args_ptr));
		}

		void flattening_helper::reset(bool _enabled)
		{
			enabled = _enabled;
			num_collapsed = 0;
			in_begin_end = false;
		}

		void flattening_helper::force_disable()
		{
			if (enabled)
			{
				rsx_log.warning("FIFO optimizations have been disabled as the application is not compatible with per-frame analysis");

				reset(false);
				fifo_hint = optimization_hint::application_not_compatible;
			}
		}

		void flattening_helper::evaluate_performance(u32 total_draw_count)
		{
			if (!enabled)
			{
				if (fifo_hint == optimization_hint::application_not_compatible)
				{
					// Not compatible, do nothing
					return;
				}

				if (total_draw_count <= 2000)
				{
					// Low draw call pressure
					fifo_hint = optimization_hint::load_low;
					return;
				}

				if (fifo_hint == optimization_hint::load_unoptimizable)
				{
					// Nope, wait for stats to change
					return;
				}
			}

			if (enabled)
			{
				// Currently activated. Check if there is any benefit
				if (num_collapsed < 500)
				{
					// Not worth it, disable
					enabled = false;
					fifo_hint = load_unoptimizable;
				}

				u32 real_total = total_draw_count + num_collapsed;
				if (real_total <= 2000)
				{
					// Low total number of draws submitted, no need to keep trying for now
					enabled = false;
					fifo_hint = load_low;
				}

				reset(enabled);
			}
			else
			{
				// Not enabled, check if we should try enabling
				ensure(total_draw_count > 2000);
				if (fifo_hint != load_unoptimizable)
				{
					// If its set to unoptimizable, we already tried and it did not work
					// If it resets to load low (usually after some kind of loading screen) we can try again
					ensure(in_begin_end == false); // "Incorrect initial state"
					ensure(num_collapsed == 0);
					enabled = true;
				}
			}
		}

		flatten_op flattening_helper::test(register_pair& command)
		{
			u32 flush_cmd = ~0u;
			switch (const u32 reg = (command.reg >> 2))
			{
			case NV4097_SET_BEGIN_END:
			{
				in_begin_end = !!command.value;

				if (command.value)
				{
					// This is a BEGIN call
					if (!deferred_primitive) [[likely]]
					{
						// New primitive block
						deferred_primitive = command.value;
					}
					else if (deferred_primitive == command.value)
					{
						// Same primitive can be chanined; do nothing
						command.reg = FIFO_DISABLED_COMMAND;
					}
					else
					{
						// Primitive command has changed!
						// Flush
						flush_cmd = command.value;
					}
				}
				else if (deferred_primitive)
				{
					command.reg = FIFO_DRAW_BARRIER;
					draw_count++;
				}
				else
				{
					rsx_log.error("Fifo flattener misalignment, disable FIFO reordering and report to developers");
					in_begin_end = false;
					flush_cmd = 0u;
				}

				break;
			}
			case NV4097_DRAW_ARRAYS:
			case NV4097_DRAW_INDEX_ARRAY:
			{
				// TODO: Check type
				break;
			}
			default:
			{
				if (draw_count) [[unlikely]]
				{
					if (m_register_properties[reg] & register_props::always_ignore) [[unlikely]]
					{
						// Always ignore
						command.reg = FIFO_DISABLED_COMMAND;
					}
					else
					{
						// Flush
						flush_cmd = (in_begin_end) ? deferred_primitive : 0u;
					}
				}
				else
				{
					// Nothing to do
					return NOTHING;
				}

				break;
			}
			}

			if (flush_cmd != ~0u)
			{
				num_collapsed += draw_count? (draw_count - 1) : 0;
				draw_count = 0;
				deferred_primitive = flush_cmd;

				return in_begin_end ? EMIT_BARRIER : EMIT_END;
			}

			return NOTHING;
		}
	}

#ifdef RPCS3_UWP
	// Microseconds the RSX thread sleeps per check once the FIFO has been empty (or jumping to
	// itself) for 1 ms, instead of spinning; 0 = spin as RPCS3 does. LocalState/rsx_idle_sleep.
	// Spinning takes a hardware thread the SPUs and PPU need on the Xbox: in Portal 2, 200 us
	// removed the periodic stalls (16 slow frames -> 0) and halved the RSX thread's CPU time.
	u32 g_uwp_rsx_idle_sleep_us = 200;

	// Copy the FIFO cache line holding PUT without the atomic re-read (see fetch_u32).
	// LocalState/fifo_partial_line_atomic turns it off.
	bool g_uwp_fifo_partial_line = true;

	// Copy a FIFO cache line plainly once it has failed the atomic read for 50 us (see fetch_u32).
	// LocalState/fifo_no_retry_cap turns it off.
	bool g_uwp_fifo_retry_cap = true;

	bool g_uwp_idle_reports = true; // LocalState/idle_reports_off turns it off (test runs)
	static atomic_t<u32> g_uwp_rsx_wake_seq{0};
	bool g_uwp_rsx_nap_wake = true; // LocalState/rsx_nap_plain turns it off (uwp_main.cpp)

	void uwp_rsx_wake()
	{
		g_uwp_rsx_wake_seq++;
		g_uwp_rsx_wake_seq.notify_all();
	}

	void uwp_rsx_nap(u32 usec, const atomic_bitmask_t<eng_interrupt_reason>& mask)
	{
		if (!g_uwp_rsx_nap_wake)
		{
			thread_ctrl::wait_for(usec, false);
			return;
		}

		const u32 seq = g_uwp_rsx_wake_seq.load();

		if (mask)
		{
			// Something is already waiting for the RSX thread
			return;
		}

		g_uwp_rsx_wake_seq.wait(seq, atomic_wait_timeout{u64{usec} * 1000});
	}

	// The run loop looks after the occlusion reports, flush requests and other contexts once every 64 rounds. A round with
	// a nap takes ~1 ms on the Xbox, so a game that waited for a report with nothing left in the FIFO got it up to 64 ms
	// late, two or three times per frame (Earth Defense Force 2025: 200 ms frames, everything idle). Look after every nap,
	// and do not nap in the first 5 ms while a report is due.
	static void uwp_idle_backoff(u64 idle_since, const atomic_bitmask_t<eng_interrupt_reason>& mask, bool report_due, u64& cycles)
	{
		uwp_rsx_scope uwp_scope(uwp_phase_fifo_idle);
		if (const u64 idle = get_system_time() - idle_since; g_uwp_rsx_idle_sleep_us && idle >= (report_due && g_uwp_idle_reports ? 5000 : 1000))
		{
			uwp_rsx_nap(g_uwp_rsx_idle_sleep_us, mask);
			if (g_uwp_idle_reports)
				cycles = 0;
		}
		else
			std::this_thread::yield();
	}
#else
	static void uwp_idle_backoff(u64, const atomic_bitmask_t<eng_interrupt_reason>&, bool, u64&)
	{
		std::this_thread::yield();
	}
#endif

	void thread::run_FIFO()
	{
		FIFO::register_pair command;
		fifo_ctrl->read(command);
		const auto cmd = command.reg;

		if (cmd & (0xffff0000 | RSX_METHOD_NON_METHOD_CMD_MASK)) [[unlikely]]
		{
			// Check for special FIFO commands
			switch (cmd)
			{
			case FIFO::FIFO_NOP:
			{
				if (performance_counters.state == FIFO::state::running)
				{
					performance_counters.FIFO_idle_timestamp = get_system_time();
					performance_counters.state = FIFO::state::nop;
				}

				return;
			}
			case FIFO::FIFO_EMPTY:
			{
#ifdef RPCS3_UWP
				g_uwp_fifo.empty++;
#endif
				if (performance_counters.state == FIFO::state::running)
				{
					performance_counters.FIFO_idle_timestamp = get_system_time();
					performance_counters.state = FIFO::state::empty;
				}
				else
				{
					uwp_idle_backoff(performance_counters.FIFO_idle_timestamp, eng_interrupt_mask, zcull_ctrl->has_pending(), m_cycles_counter);
				}

				return;
			}
			case FIFO::FIFO_BUSY:
			{
				// Do something else
				return;
			}
			case FIFO::FIFO_ERROR:
			{
				rsx_log.error("FIFO error: possible desync event (last cmd = 0x%x)", get_fifo_cmd());
#ifdef RPCS3_UWP
				if (static atomic_t<u32> s_hist{0}; s_hist++ < 4)
				{
					const uwp_call_note& n = s_uwp_calls[(fifo_ctrl->get_pos() >> 4) % std::size(s_uwp_calls)];
					std::string mem;
					for (u32 a = (fifo_ctrl->get_pos() & ~127u) - 1024; a < (fifo_ctrl->get_pos() & ~127u) + 512; a += 4)
						fmt::append(mem, "%s%08x", a % 32 ? " " : "\n   ", [&] { const u32 ea = fifo_ctrl->translate_address(a); return ea == umax ? 0xdeadbeefu : static_cast<u32>(vm::read32(ea)); }());
					rsx_log.error("UWP FIFO called block 0x%x: %s, first word 0x%08x (earlier 0x%08x), called %u times, at ms %u (first) %u %u, now %u, io 0x%x = guest 0x%x, memory from -0x400:%s", n.addr,
						n.addr == fifo_ctrl->get_pos() ? "known" : "NOT this one", n.word, n.old_word, n.count, n.first_frame, n.before, n.last_frame, static_cast<u32>(get_system_time() / 1000), fifo_ctrl->get_pos(), fifo_ctrl->translate_address(fifo_ctrl->get_pos()), mem);
					rsx_log.error("UWP FIFO at desync: %s | restore point 0x%x, last jump from 0x%x, code start 0x%x | %s",
						fifo_ctrl->uwp_describe(), restore_point, last_code_jump, last_known_code_start, fifo_ctrl->uwp_history());
				}
#endif
				recover_fifo();
				return;
			}
			}

			// Check for flow control
			if (bit_set<2> jump_type; jump_type
				.set_unsafe(0, (cmd & RSX_METHOD_OLD_JUMP_CMD_MASK) == RSX_METHOD_OLD_JUMP_CMD)
				.set_unsafe(1, (cmd & RSX_METHOD_NEW_JUMP_CMD_MASK) == RSX_METHOD_NEW_JUMP_CMD)
				.any())
			{
				const u32 offs = cmd & (jump_type.test_unsafe(0) ? RSX_METHOD_OLD_JUMP_OFFSET_MASK : RSX_METHOD_NEW_JUMP_OFFSET_MASK);
				if (offs == fifo_ctrl->get_pos())
				{
					//Jump to self. Often preceded by NOP
					if (performance_counters.state == FIFO::state::running)
					{
						performance_counters.FIFO_idle_timestamp = get_system_time();
						sync_point_request.release(true);
					}
#ifdef RPCS3_UWP
					else if (performance_counters.state == FIFO::state::spinning)
					{
						uwp_idle_backoff(performance_counters.FIFO_idle_timestamp, eng_interrupt_mask, zcull_ctrl->has_pending(), m_cycles_counter);
					}
#endif

					performance_counters.state = FIFO::state::spinning;
				}
				else
				{
					last_known_code_start = offs;
				}

#ifdef RPCS3_UWP
				g_uwp_fifo.jumps++;
#endif
				//rsx_log.warning("rsx jump(0x%x) #addr=0x%x, cmd=0x%x, get=0x%x, put=0x%x", offs, m_ioAddress + get, cmd, get, put);
				fifo_ctrl->set_get(offs, cmd);
				return;
			}
			if ((cmd & RSX_METHOD_CALL_CMD_MASK) == RSX_METHOD_CALL_CMD)
			{
				if (fifo_ret_addr != RSX_CALL_STACK_EMPTY)
				{
					// Only one layer is allowed in the call stack.
					rsx_log.error("FIFO: CALL found inside a subroutine (last cmd = 0x%x)", get_fifo_cmd());
					recover_fifo();
					return;
				}

				const u32 offs = cmd & RSX_METHOD_CALL_OFFSET_MASK;
#ifdef RPCS3_UWP
				g_uwp_fifo.calls++;
#endif
				fifo_ret_addr = fifo_ctrl->get_pos() + 4;
#ifdef RPCS3_UWP
				{
					uwp_call_note& n = s_uwp_calls[(offs >> 4) % std::size(s_uwp_calls)];
					const u32 ea = fifo_ctrl->translate_address(offs);
					const u32 word = ea == umax ? 0 : static_cast<u32>(vm::read32(ea));
					if (n.addr != offs)
						n = {offs, word, word, 0, 0, 0, static_cast<u32>(get_system_time() / 1000)};
					n.before = n.last_frame, n.last_frame = static_cast<u32>(get_system_time() / 1000), n.count++;
					if (n.word != word)
						n.old_word = n.word, n.word = word;
				}
#endif
				fifo_ctrl->set_get(offs);
				last_known_code_start = offs;
				return;
			}
			if ((cmd & RSX_METHOD_RETURN_MASK) == RSX_METHOD_RETURN_CMD)
			{
				if (fifo_ret_addr == RSX_CALL_STACK_EMPTY)
				{
					rsx_log.error("FIFO: RET found without corresponding CALL (last cmd = 0x%x)", get_fifo_cmd());
					recover_fifo();
					return;
				}

				// Optimize returning to another CALL
				if ((ctrl->put & ~3) != fifo_ret_addr)
				{
					if (u32 addr = fifo_ctrl->translate_address(fifo_ret_addr); addr != umax)
					{
						const u32 cmd0 = vm::read32(addr);

						// Check for missing step flags, in case the user is single-stepping in the debugger
						if ((cmd0 & RSX_METHOD_CALL_CMD_MASK) == RSX_METHOD_CALL_CMD && cpu_flag::dbg_step - state)
						{
							fifo_ctrl->set_get(cmd0 & RSX_METHOD_CALL_OFFSET_MASK);
							last_known_code_start = ctrl->get;
							fifo_ret_addr += 4;
							return;
						}
					}
				}

				fifo_ctrl->set_get(std::exchange(fifo_ret_addr, RSX_CALL_STACK_EMPTY));
				last_known_code_start = fifo_ctrl->get_pos();
				return;
			}

			// If we reached here, this is likely an error
			fmt::throw_exception("Unexpected command 0x%x (last cmd: 0x%x)", cmd, fifo_ctrl->last_cmd());
		}

		if (const auto state = performance_counters.state;
			state != FIFO::state::running)
		{
			performance_counters.state = FIFO::state::running;

			// Hack: Delay FIFO wake-up according to setting
			// NOTE: The typical spin setup is a NOP followed by a jump-to-self
			// NOTE: There is a small delay when the jump address is dynamically edited by cell
			if (state != FIFO::state::nop)
			{
				fifo_wake_delay();
			}

			// Update performance counters with time spent in idle mode
			performance_counters.idle_time += (get_system_time() - performance_counters.FIFO_idle_timestamp);
		}

		do
		{
			if (capture_current_frame) [[unlikely]]
			{
				const u32 reg = (command.reg & 0xfffc) >> 2;
				const u32 value = command.value;

				frame_debug.command_queue.emplace_back(reg, value);

				if (!(reg == NV406E_SET_REFERENCE || reg == NV406E_SEMAPHORE_RELEASE || reg == NV406E_SEMAPHORE_ACQUIRE))
				{
					// todo: handle nv406e methods better?, do we care about call/jumps?
					rsx::frame_capture_data::replay_command replay_cmd;
					replay_cmd.rsx_command = std::make_pair((reg << 2) | (1u << 18), value);

					auto& commands = frame_capture.replay_commands;
					commands.push_back(replay_cmd);

					switch (reg)
					{
					case NV3089_IMAGE_IN:
						capture::capture_image_in(this, commands.back());
						break;
					case NV0039_BUFFER_NOTIFY:
						capture::capture_buffer_notify(this, commands.back());
						break;
					default:
					{
						static constexpr std::array<std::pair<u32, u32>, 3> ranges
						{{
							{NV308A_COLOR, 0x700},
							{NV4097_SET_TRANSFORM_PROGRAM, 32},
							{NV4097_SET_TRANSFORM_CONSTANT, 32}
						}};

						// Use legacy logic - enqueue leading command with count
						// Then enqueue each command arg alone with a no-op command
						for (const auto& range : ranges)
						{
							if (reg >= range.first && reg < range.first + range.second)
							{
								const u32 remaining = std::min<u32>(fifo_ctrl->get_remaining_args_count() + 1,
									(fifo_ctrl->last_cmd() & RSX_METHOD_NON_INCREMENT_CMD_MASK) ? -1 : (range.first + range.second) - reg);

								commands.back().rsx_command.first = (fifo_ctrl->last_cmd() & RSX_METHOD_NON_INCREMENT_CMD_MASK) | (reg << 2) | (remaining << 18);

								for (u32 i = 1; i < remaining && fifo_ctrl->get_pos() + i * 4 != (ctrl->put & ~3); i++)
								{
									replay_cmd.rsx_command = std::make_pair(0, vm::read32(fifo_ctrl->translate_address(fifo_ctrl->get_pos()) + (i * 4)));

									commands.push_back(replay_cmd);
								}

								break;
							}
						}

						break;
					}
					}
				}
			}

			if (m_flattener.is_enabled()) [[unlikely]]
			{
				switch(m_flattener.test(command))
				{
				case FIFO::NOTHING:
				{
					break;
				}
				case FIFO::EMIT_END:
				{
					// Emit end command to close existing scope
					AUDIT(m_ctx->in_begin_end);
					methods[NV4097_SET_BEGIN_END](m_ctx, NV4097_SET_BEGIN_END, 0);
					break;
				}
				case FIFO::EMIT_BARRIER:
				{
					AUDIT(m_ctx->in_begin_end);
					methods[NV4097_SET_BEGIN_END](m_ctx, NV4097_SET_BEGIN_END, 0);
					methods[NV4097_SET_BEGIN_END](m_ctx, NV4097_SET_BEGIN_END, m_flattener.get_primitive());
					break;
				}
				default:
				{
					fmt::throw_exception("Unreachable");
				}
				}

				if (command.reg == FIFO::FIFO_DISABLED_COMMAND)
				{
					// Optimized away
					continue;
				}
			}

			const u32 reg = (command.reg & 0xffff) >> 2;
			const u32 value = command.value;

#ifdef RPCS3_UWP
			g_uwp_fifo.commands++;
#endif
			m_ctx->register_state->decode(reg, value);

			const bool value_changed = m_ctx->register_state->latch != value;
			if (value_changed)
			{
				// Mark the decoded draw state that depends on this register. Applies to method registers too.
				m_ctx->draw_state.pending |= draw_state_signals[reg];
			}

			if (auto method = methods[reg])
			{
#ifdef RPCS3_UWP
				g_uwp_rsx_where.release((u32{uwp_phase_method} << 16) | reg);
				method(m_ctx, reg, value);
				g_uwp_rsx_where.release(u32{uwp_phase_fifo} << 16);
#else
				method(m_ctx, reg, value);
#endif

				if (state & cpu_flag::again)
				{
					m_ctx->register_state->decode(reg, m_ctx->register_state->latch);
					break;
				}
			}
			else if (value_changed)
			{
				// Something changed, set signal flags if any specified
				m_ctx->graphics_state |= state_signals[reg];
			}
		}
		while (fifo_ctrl->read_unsafe(command));

#ifdef RPCS3_UWP
		// With the atomic FIFO, fetch_u32 sets GET at every refill (1 KB at most), jump and empty FIFO, and a semaphore wait
		// sets it too. After every packet as well, the store took the cache line with GET and PUT from the game ~100,000
		// times a frame.
		if (!g_cfg.core.rsx_fifo_accuracy)
#endif
		fifo_ctrl->sync_get();
	}
}
