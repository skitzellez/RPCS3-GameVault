// Copyright (c) 2026 Skitzelles - part of RPCS3 for Game Vault (github.com/skitzellez/RPCS3-GameVault), GPL-2.0.
//
// RPCS3 for Game Vault (test only, off unless <config>/gpu_profile.txt exists): GPU time of every draw from timestamp
// queries, summed per shader program, the costliest logged every 5 s. Just Cause 2 spent 0.2-1 s of GPU time a frame
// with the GPU otherwise idle (2026-12-05); half the resolution was 5x faster, so one per-pixel shader is the suspect.
// Written for Dozen (Vulkan on D3D12, the only driver on the Xbox): the two queries of a draw are reset right before
// they are written, inside the render pass (Dozen records it like any command; other drivers may not allow it).

#pragma once

#ifdef RPCS3_UWP

#include "vkutils/device.h"
#include "Emu/system_config.h"
#include "Emu/Cell/timers.hpp"
#include "Utilities/File.h"
#include <unordered_map>
#include <vector>
#include <algorithm>

namespace vk
{
	struct uwp_gpu_profile
	{
		struct rec
		{
			const void* program;
			u32 width, height;
		};
		struct total
		{
			u64 ns = 0, draws = 0;
			u32 width = 0, height = 0;
		};

		static constexpr u32 c_max_draws = 4096;
		static constexpr u32 c_max_cbs = 256;   // command buffers a frame (their own query range after the draws')
		u32 cb_used[3]{};
		u64 cb_ns = 0, cb_count = 0;
		VkDevice dev = VK_NULL_HANDLE;
		VkQueryPool pools[3]{};
		u32 used[3]{};
		std::vector<rec> recs[3];
		u32 cur = 0;
		int enabled = -1;
		f64 period_ns = 1.;
		std::unordered_map<const void*, total> totals;
		u64 frames = 0, last_log = 0;
		u64 span_ns = 0, gap_ns = 0;   // first draw start to last draw end; the biggest gap between two draws
		const void* gap_next = nullptr; // the program drawn right after that gap
		u32 gap_w = 0, gap_h = 0;

		static uwp_gpu_profile& get()
		{
			static uwp_gpu_profile p;
			return p;
		}

		bool on(const vk::render_device& device)
		{
			if (enabled < 0)
			{
				enabled = fs::is_file(fs::get_config_dir() + "gpu_profile.txt") ? 1 : 0;
				if (enabled)
				{
					dev = device;
					period_ns = device.gpu().get_limits().timestampPeriod;
					for (auto& pool : pools)
					{
						const VkQueryPoolCreateInfo info{ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = (c_max_draws + c_max_cbs) * 2 };
						if (vkCreateQueryPool(dev, &info, nullptr, &pool) != VK_SUCCESS)
							enabled = 0;
					}
					rsx_log.success("UWP GPU profile: %s (timestamp period %.2f ns)", enabled ? "on" : "could not make query pools", period_ns);
				}
			}
			return enabled == 1;
		}

		// before a draw: its index, or -1
		s32 begin(const vk::render_device& device, VkCommandBuffer cmd)
		{
			if (!on(device) || used[cur] >= c_max_draws)
				return -1;
			const u32 index = used[cur]++;
			vkCmdResetQueryPool(cmd, pools[cur], index * 2, 2);
			vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pools[cur], index * 2);
			return static_cast<s32>(index);
		}

		// a whole command buffer: right after it begins / right before it ends (outside render passes)
		s32 cb_begin(VkCommandBuffer cmd)
		{
			if (enabled != 1 || cb_used[cur] >= c_max_cbs)
				return -1;
			const u32 q = (c_max_draws + cb_used[cur]++) * 2;
			vkCmdResetQueryPool(cmd, pools[cur], q, 2);
			vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pools[cur], q);
			return static_cast<s32>(q);
		}
		void cb_end(VkCommandBuffer cmd, s32 q)
		{
			if (q >= 0)
				vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pools[cur], q + 1);
		}

		void end(VkCommandBuffer cmd, s32 index, const void* program, u32 width, u32 height)
		{
			if (index < 0)
				return;
			vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pools[cur], index * 2 + 1);
			recs[cur].push_back({ program, width, height });
		}

		// once a frame: read the oldest frame's queries (two frames back, done by now), sum, log now and then
		void frame()
		{
			if (enabled != 1)
				return;
			cur = (cur + 1) % 3;
			const u32 n = used[cur];
			if (n)
			{
				std::vector<u64> ts(n * 2);
				if (vkGetQueryPoolResults(dev, pools[cur], 0, n * 2, ts.size() * sizeof(u64), ts.data(), sizeof(u64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
				{
					u64 first = ~0ull, last = 0, prev_end = 0;
					for (u32 i = 0; i < n && i < recs[cur].size(); i++)
					{
						if (ts[i * 2 + 1] >= ts[i * 2])
						{
							first = std::min(first, ts[i * 2]);
							last = std::max(last, ts[i * 2 + 1]);
							if (prev_end && ts[i * 2] > prev_end)
							{
								const u64 gap = static_cast<u64>((ts[i * 2] - prev_end) * period_ns);
								if (gap > gap_ns)
									gap_ns = gap, gap_next = recs[cur][i].program, gap_w = recs[cur][i].width, gap_h = recs[cur][i].height;
							}
							prev_end = std::max(prev_end, ts[i * 2 + 1]);
						}
						if (ts[i * 2 + 1] < ts[i * 2])
							continue;
						auto& t = totals[recs[cur][i].program];
						t.ns += static_cast<u64>((ts[i * 2 + 1] - ts[i * 2]) * period_ns);
						t.draws++;
						t.width = recs[cur][i].width;
						t.height = recs[cur][i].height;
					}
					if (last > first)
						span_ns += static_cast<u64>((last - first) * period_ns);
					frames++;
				}
			}
			if (const u32 nc = cb_used[cur])
			{
				std::vector<u64> cts(nc * 2);
				if (vkGetQueryPoolResults(dev, pools[cur], c_max_draws * 2, nc * 2, cts.size() * sizeof(u64), cts.data(), sizeof(u64), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
				{
					for (u32 i = 0; i < nc; i++)
						if (cts[i * 2 + 1] >= cts[i * 2])
							cb_ns += static_cast<u64>((cts[i * 2 + 1] - cts[i * 2]) * period_ns), cb_count++;
				}
			}
			cb_used[cur] = 0;
			used[cur] = 0;
			recs[cur].clear();

			const u64 now = get_system_time();
			if (frames && now - last_log >= 5'000'000)
			{
				std::vector<std::pair<const void*, total>> list(totals.begin(), totals.end());
				std::sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
				u64 all = 0;
				for (const auto& e : list)
					all += e.second.ns;
				std::string text;
				for (usz i = 0; i < list.size() && i < 8; i++)
					text += fmt::format(" | %p %.1f ms/frame %.1f draws/frame %ux%u", list[i].first, list[i].second.ns / 1e6 / frames,
						static_cast<f64>(list[i].second.draws) / frames, list[i].second.width, list[i].second.height);
				rsx_log.success("UWP GPU profile: command buffers %.1f ms a frame (%.1f of them), draws %.1f ms (first draw to last %.1f ms; biggest gap %.1f ms, then %p at %ux%u) over %llu frames, %u programs%s",
					cb_ns / 1e6 / frames, static_cast<f64>(cb_count) / frames, all / 1e6 / frames, span_ns / 1e6 / frames, gap_ns / 1e6, gap_next, gap_w, gap_h, frames, list.size(), text);
				cb_ns = cb_count = 0;
				span_ns = gap_ns = 0;
				gap_next = nullptr;
				totals.clear();
				frames = 0;
				last_log = now;
			}
		}
	};
}

#endif
