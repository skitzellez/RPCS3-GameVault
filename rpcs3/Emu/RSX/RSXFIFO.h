#pragma once

#include "util/types.hpp"
#include "Emu/RSX/gcm_enums.h"

#include <span>

struct RsxDmaControl;

namespace rsx
{
	class thread;
	struct rsx_iomap_table;

	namespace FIFO
	{
		enum internal_commands : u32
		{
			FIFO_NOP = 0xBABEF1F4,
			FIFO_EMPTY = 0xDEADF1F0,
			FIFO_BUSY = 0xBABEF1F0,
			FIFO_ERROR = 0xDEADBEEF,
			FIFO_PACKET_BEGIN = 0xF1F0,
			FIFO_DISABLED_COMMAND = 0xF1F4,
			FIFO_DRAW_BARRIER = 0xF1F8,
		};

		enum flatten_op : u32
		{
			NOTHING = 0,
			EMIT_END = 1,
			EMIT_BARRIER = 2
		};

		enum class state : u8
		{
			running = 0,
			empty = 1,    // PUT == GET
			spinning = 2, // Puller continuously jumps to self addr (synchronization technique)
			nop = 3,      // Puller is processing a NOP command
			lock_wait = 4,// Puller is processing a lock acquire
			paused = 5,   // Puller is paused externallly
		};

		enum class interrupt_hint : u8
		{
			conditional_render_eval = 1,
			zcull_sync = 2
		};

		struct register_pair
		{
			u32 reg;
			u32 value;

			void set(u32 reg, u32 val)
			{
				this->reg = reg;
				this->value = val;
			}
		};

		class flattening_helper
		{
			enum register_props : u8
			{
				none = 0,
				skip_on_match = 1,
				always_ignore = 2
			};

			enum optimization_hint : u8
			{
				unknown,
				load_low,
				load_unoptimizable,
				application_not_compatible
			};

			// Workaround for MSVC, C2248
			static constexpr u8 register_props_always_ignore = register_props::always_ignore;

			static constexpr std::array<u8, 0x10000 / 4> m_register_properties = []
			{
				constexpr std::array<std::pair<u32, u32>, 4> ignorable_ranges =
				{{
					// General
					{ NV4097_INVALIDATE_VERTEX_FILE, 3 }, // PSLight clears VERTEX_FILE[0-2]
					{ NV4097_INVALIDATE_VERTEX_CACHE_FILE, 1 },
					{ NV4097_INVALIDATE_L2, 1 },
					{ NV4097_INVALIDATE_ZCULL, 1 }
				}};

				std::array<u8, 0x10000 / 4> register_properties{};

				for (const auto& method : ignorable_ranges)
				{
					for (u32 i = 0; i < method.second; ++i)
					{
						register_properties[method.first + i] |= register_props_always_ignore;
					}
				}

				return register_properties;
			}();

			u32 deferred_primitive = 0;
			u32 draw_count = 0;
			bool in_begin_end = false;

			bool enabled = false;
			u32  num_collapsed = 0;
			optimization_hint fifo_hint = unknown;

			void reset(bool _enabled);

		public:
			flattening_helper() = default;
			~flattening_helper() = default;

			u32 get_primitive() const { return deferred_primitive; }
			bool is_enabled() const { return enabled; }

			void force_disable();
			void evaluate_performance(u32 total_draw_count);
			inline flatten_op test(register_pair& command);
		};

		// A context's virtual FIFO channel while the puller runs another one.
		// Real hardware construct. PFIFO keeps these in RAMFC.
		struct channel_state
		{
			RsxDmaControl* ctrl = nullptr;
			u32 dma_address = 0;

			// Where the puller stopped. Channels only switch between packets.
			u32 get = 0;

			// Call stack and rollback point
			u32 ret_addr = RSX_CALL_STACK_EMPTY;
			u32 saved_ret_addr = RSX_CALL_STACK_EMPTY;
			u32 restore_point = 0;

			state puller_state = state::running;
			flattening_helper flattener;
		};

#ifdef RPCS3_UWP
	}
	extern bool g_uwp_fifo_fast; // LocalState/fifo_fast_off (test)
	namespace FIFO
	{
#endif
		class FIFO_control
		{
		private:
			mutable rsx::thread* m_thread;
			RsxDmaControl* m_ctrl = nullptr;
			const rsx::rsx_iomap_table* m_iotable;
			u32 m_fifo_pos = 0;

			u32 m_memwatch_addr = 0;
			u32 m_memwatch_cmp = 0;

			u32 m_command_reg = 0;
			u32 m_command_inc = 0;
			u32 m_remaining_commands = 0;
			u32 m_args_ptr = 0;
			u32 m_cmd = ~0u;
			u32 m_next_cmd_entry = ~0u;
#ifdef RPCS3_UWP
			u32 m_uwp_packet_start = 0; // header address of the packet being read
			// Last 32 headers read (address, word, repeats of the same word right after it), for the log on a FIFO error
			struct uwp_hdr { u32 pos, cmd, reps; };
			uwp_hdr m_uwp_hist[32]{};
			u32 m_uwp_hist_n = 0;
#endif

			u32 m_cache_addr = 0;
			u32 m_cache_size = 0;
			alignas(64) std::byte m_cache[8][128];

		public:
			FIFO_control(rsx::thread* pctrl);
			~FIFO_control() = default;

			u32 translate_address(u32 addr) const;

			std::pair<bool, u32> fetch_u32(u32 addr);
			void invalidate_cache() { m_cache_size = 0; }

			u32 get_pos() const { return m_fifo_pos; }
			u32 last_cmd() const { return m_cmd; }
#ifdef RPCS3_UWP
			// Game Vault: FIFO reader state and the words around the current packet (memory vs cache), for the log
			std::string uwp_describe() const;
			// Game Vault 12-12: true while the reader is between a packet's header and its last argument. A rollback
			// point taken there makes recover_fifo restart on a data word (RSXThread.cpp).
			std::string uwp_history() const;
			bool uwp_inside_packet() const { return m_next_cmd_entry != umax && m_fifo_pos > m_uwp_packet_start && m_fifo_pos < m_next_cmd_entry; }
#endif
			void sync_get() const;
#ifdef RPCS3_UWP
			// Arguments of the current packet that are in the cache and before PUT (atomic FIFO only). PUT is read once for all
			// of them: fine as long as nothing between them can wait (see Ridge Racer 7 in fetch_u32), so only for plain registers.
			u32 uwp_cached_args(const be_t<u32>*& args, u32& reg, u32& inc) const
			{
				const u32 first = m_fifo_pos + 4;
				const u32 off = first - m_cache_addr;
				if (!m_remaining_commands || off >= m_cache_size)
					return 0;
				u32 n = std::min<u32>(m_remaining_commands, (m_cache_size - off) / 4);
				if (const u32 ahead = (m_ctrl->put & ~3) - first; ahead < n * 4)
					n = ahead / 4;
				args = reinterpret_cast<const be_t<u32>*>(+m_cache[0] + off);
				inc = m_command_inc;
				reg = m_command_reg + inc;
				return n;
			}
			void uwp_skip_args(u32 n)
			{
				m_command_reg += m_command_inc * n;
				m_remaining_commands -= n;
				m_fifo_pos += 4 * n;
				m_args_ptr += 4 * n;
			}
			void uwp_get_at_put(u32 addr) const;
#endif
			std::span<const u32> get_current_arg_ptr(u32 length_in_words) const;
			u32 get_remaining_args_count() const { return m_remaining_commands; }
			void restore_state(u32 cmd, u32 count, u32 position);

			// Channel switch. The caller is expected to manually set GET afterwards.
			void set_channel(RsxDmaControl* ctrl);

			void inc_get(bool wait);
			void set_get(u32 get, u32 spin_cmd = 0);
			void abort();

			template <bool = true>
			u32 read_put() const;

			void read(register_pair& data);
			inline bool read_unsafe(register_pair& data);
			bool skip_methods(u32 count);
		};
	}
}
