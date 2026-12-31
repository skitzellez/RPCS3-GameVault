// Vulkan command recording on a thread of its own.
//
// On the Xbox, Mesa's Dozen turns every vkCmd* call into D3D12 calls right away, on the calling thread. Games with 10,000+
// draws a frame spend a quarter or more of the RSX thread in there while other cores are free. Here the RSX thread ("owner")
// only copies the arguments into a ring; one worker plays them back in the same order.
//
// Why that is allowed: a command buffer has to be complete only when it is submitted, and everything it uses has to stay
// alive until the GPU is done with it. So vkQueueSubmit (and every call that needs the command pools for itself) first
// waits for the worker ("drain"). vkUpdateDescriptorSets goes through the ring too: sets are written right before their bind.
// Calls of other threads are not queued: they use command buffers of their own.

#include <windows.h>
#include <vulkan/vulkan.h>
#include <atomic>
#include <cstring>
#include <cstdint>
#include <tuple>
#include <type_traits>
#include <new>
#include <intrin.h>

extern "C"
{
	extern const char* const uwp_vk_names[];
	extern const size_t uwp_vk_count;
	extern void* uwp_vk_ptrs[];

	// 1 = record on the worker, 0 = call the driver directly. May change at any time, taken over at the next submit.
	volatile int uwp_vkrec_want = 0; // set by uwp_main.cpp: on, unless LocalState/vk_thread_off
	volatile int uwp_vkrec_stress = 0; // test: 1 = makes descriptor pools all the time while the worker plays, 2 = the same with a drain

	// Test (LocalState/vkrec_sync, a number): wait for the worker after these commands. 1 = all, 2 = queries, 4 = events,
	// 8 = fill/dispatch, 16 = draws and state, 32 = barriers, 64 = begin/reset of command buffers, 128 = descriptor sets,
	// 256 = close the command buffer on the owner (the old bug), 512 = submit on the worker, 1024 = worker with the owner's float settings
	volatile int uwp_vkrec_sync = 0;

	struct uwp_vkrec_stats
	{
		uint64_t packets, bytes, publishes, wakes, drains, drain_wait_us, full_waits, foreign, direct, worker_us;
	};
}

namespace
{
	using u8 = uint8_t;
	using u32 = uint32_t;
	using u64 = uint64_t;

	constexpr u64 ring_size = 4u << 20;
	constexpr u64 max_packet = 256u << 10;
	constexpr u64 publish_step = 32u << 10; // hand over in bundles: the worker gets something to do without a wake per draw

	struct alignas(16) packet
	{
		void (*fn)(void*); // null = rest of the ring is unused
		u64 size;
	};

	u8* g_ring = nullptr;
	DWORD g_worker_id = 0;
	packet* volatile g_playing = nullptr;
	void (*g_played[16])(void*){}; // last commands, for error reports
	u32 g_played_n = 0;
	HANDLE g_worker = nullptr;
	HANDLE g_wake = nullptr;

	// Owner side
	alignas(64) u64 g_head = 0;      // next byte to write (never wraps)
	u64 g_published = 0;             // what the worker was told
	u64 g_tail_seen = 0;             // last known g_tail
	std::atomic<u32> g_owner_csr{0x1f80};

	// The last submits, for freeze reports: is the graphics chip done with them?
	struct submit_note { VkFence fence; u64 start, end; bool over; };
	submit_note g_submits[8]{};
	std::atomic<u32> g_submit_n{0};
	SRWLOCK g_submit_lock = SRWLOCK_INIT; // a fence in g_submits exists as long as this is held

	// Before a fence is destroyed or used again: the freeze report must not ask the driver about it any more (the app
	// crashed in vkGetFenceStatus, 12-31)
	void forget_fences(u32 count, const VkFence* fences)
	{
		AcquireSRWLockExclusive(&g_submit_lock);
		for (auto& s : g_submits)
			for (u32 i = 0; i < count; i++)
				if (s.fence == fences[i])
					s.fence = VK_NULL_HANDLE, s.over = true; // only done fences are destroyed or reset
		ReleaseSRWLockExclusive(&g_submit_lock);
	}

	VkDevice g_device = VK_NULL_HANDLE;
	std::atomic<DWORD> g_owner{0};   // thread id
	std::atomic<bool> g_active{false};
	uwp_vkrec_stats g_stats{};
	bool g_sync_next = false; // wait before the next command (the packet is only finished at the end of its function)
	std::atomic<u64> g_foreign{0};

	// Shared
	alignas(64) std::atomic<u64> g_avail{0};
	alignas(64) std::atomic<u64> g_tail{0};
	alignas(64) std::atomic<u32> g_sleeping{0};

	u64 now_us()
	{
		static const u64 freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<u64>(f.QuadPart); }();
		LARGE_INTEGER c;
		QueryPerformanceCounter(&c);
		return static_cast<u64>(c.QuadPart) * 1'000'000 / freq;
	}

	inline DWORD thread_id()
	{
		return GetCurrentThreadId();
	}

	DWORD WINAPI worker(void*)
	{
		u64 tail = g_tail.load(std::memory_order_relaxed);

		while (true)
		{
			u64 avail = g_avail.load(std::memory_order_acquire);

			if (avail == tail)
			{
				// The next bundle is usually only microseconds away
				for (u32 i = 0; i < 400 && avail == tail; i++)
				{
					_mm_pause();
					avail = g_avail.load(std::memory_order_acquire);
				}

				if (avail == tail)
				{
					g_sleeping.store(1, std::memory_order_seq_cst);
					if (g_avail.load(std::memory_order_seq_cst) == tail)
						WaitForSingleObject(g_wake, INFINITE);
					g_sleeping.store(0, std::memory_order_seq_cst);
					continue;
				}
			}

			while (tail != avail)
			{
				packet* p = reinterpret_cast<packet*>(g_ring + tail % ring_size);
				const u64 size = p->size;
				if (p->fn)
				{
					g_playing = p;
					g_played[g_played_n++ % 16] = p->fn;
					if (uwp_vkrec_sync & 1024) [[unlikely]]
						_mm_setcsr(g_owner_csr.load(std::memory_order_relaxed));
					p->fn(p + 1);
				}
				tail += size;
				g_tail.store(tail, std::memory_order_release);
			}
		}
	}

	void publish()
	{
		if (g_published == g_head)
			return;

		g_published = g_head;
		g_stats.publishes++;
		g_avail.store(g_head, std::memory_order_seq_cst);
		if (g_sleeping.load(std::memory_order_seq_cst) && g_sleeping.exchange(0))
		{
			g_stats.wakes++;
			SetEvent(g_wake);
		}
	}

	void wait_tail(u64 target)
	{
		for (u32 i = 0; (g_tail_seen = g_tail.load(std::memory_order_acquire)) < target; i++)
		{
			if (i < 2000)
				_mm_pause();
			else
				SwitchToThread();
		}
	}

	// Owner only: everything recorded so far has reached the driver when this returns
	void drain()
	{
		if (g_tail_seen == g_head)
			return;

		publish();
		if ((g_tail_seen = g_tail.load(std::memory_order_acquire)) == g_head)
			return;

		const u64 start = now_us();
		wait_tail(g_head);
		g_stats.drains++;
		g_stats.drain_wait_us += now_us() - start;
	}

	inline bool is_owner()
	{
		return thread_id() == g_owner.load(std::memory_order_relaxed);
	}

	// True: put it in the ring. False: call the driver now (for the owner everything before it has been played then).
	inline bool queue_it()
	{
		if (is_owner()) [[likely]]
		{
			if (g_active.load(std::memory_order_relaxed)) [[likely]]
			{
				if (g_sync_next) [[unlikely]]
					g_sync_next = false, drain();
				return true;
			}
			return false;
		}

		if (g_active.load(std::memory_order_relaxed))
		{
			// Another thread: whatever the owner handed over before comes first
			g_foreign.fetch_add(1, std::memory_order_relaxed);
			const u64 target = g_avail.load(std::memory_order_acquire);
			while (g_tail.load(std::memory_order_acquire) < target)
				SwitchToThread();
		}
		return false;
	}

	inline void drain_if_owner()
	{
		if (is_owner())
			drain();
	}

	// One packet being written
	struct writer
	{
		packet* p;
		u8* at;

		writer(void (*fn)(void*), u64 bytes)
		{
			const u64 size = (sizeof(packet) + bytes + 15) & ~u64{15};
			const u64 to_end = ring_size - g_head % ring_size;
			const u64 need = size > to_end ? size + to_end : size;

			if (g_head + need - g_tail_seen > ring_size && g_head + need - (g_tail_seen = g_tail.load(std::memory_order_acquire)) > ring_size) [[unlikely]]
			{
				publish();
				g_stats.full_waits++;
				wait_tail(g_head + need - ring_size);
			}

			if (size > to_end) [[unlikely]]
			{
				packet* skip = reinterpret_cast<packet*>(g_ring + g_head % ring_size);
				skip->fn = nullptr;
				skip->size = to_end;
				g_head += to_end;
			}

			p = reinterpret_cast<packet*>(g_ring + g_head % ring_size);
			p->fn = fn;
			p->size = size;
			at = reinterpret_cast<u8*>(p + 1);
		}

		template <typename T>
		T* one()
		{
			T* r = reinterpret_cast<T*>(at);
			at += (sizeof(T) + 7) & ~size_t{7};
			return r;
		}

		template <typename T>
		T* arr(const T* src, u64 count)
		{
			if (!src || !count)
				return nullptr;
			T* r = reinterpret_cast<T*>(at);
			std::memcpy(static_cast<void*>(r), src, sizeof(T) * count);
			at += (sizeof(T) * count + 7) & ~size_t{7};
			return r;
		}

		~writer()
		{
			g_stats.packets++;
			g_stats.bytes += p->size;
			g_head += p->size;
			if (g_head - g_published >= publish_step)
				publish();
			if (uwp_vkrec_sync & 1) [[unlikely]]
				drain();
		}
	};

	template <typename T>
	constexpr u64 room(u64 count)
	{
		return (sizeof(T) * count + 7) & ~u64{7};
	}

	inline void sync_for(int group)
	{
		if (uwp_vkrec_sync & group) [[unlikely]]
			drain();
	}

	// Owner: runs one call on the worker, in order, and waits for its answer. The Xbox driver wants a command list to be
	// recorded AND closed by one thread: closed by another one, a later submit sometimes never came back (EDF 2025, 12-30).
	// So whatever cannot be queued goes this way, never straight to the driver.
	template <typename F>
	auto on_worker(F&& call) -> decltype(call())
	{
		using R = decltype(call());
		if constexpr (std::is_void_v<R>)
		{
			struct A { std::remove_reference_t<F>* call; };
			{
				writer w([](void* d) { (*static_cast<A*>(d)->call)(); }, room<A>(1));
				*w.template one<A>() = {&call};
			}
			drain();
		}
		else
		{
			R result{};
			auto keep = [&] { result = call(); };
			on_worker(keep);
			return result;
		}
	}

	// ---- Commands with plain arguments ----
	int group_of(void* real);

	template <typename F, F* Real>
	struct simple;

	template <typename... A, void (VKAPI_PTR** Real)(A...)>
	struct simple<void (VKAPI_PTR*)(A...), Real>
	{
		using args = std::tuple<A...>;

		static void play(void* d)
		{
			std::apply(*Real, *static_cast<args*>(d));
		}

		static VKAPI_ATTR void VKAPI_CALL call(A... a)
		{
			if (!queue_it())
				return (*Real)(a...);
			{
				writer w(play, room<args>(1));
				new (w.one<args>()) args(a...);
			}
			if (uwp_vkrec_sync) [[unlikely]]
				sync_for(group_of(reinterpret_cast<void*>(Real)));
		}
	};

#define SIMPLE_COMMANDS(X) \
	X(vkCmdBindPipeline) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDispatch) X(vkCmdSetStencilWriteMask) \
	X(vkCmdSetStencilReference) X(vkCmdSetStencilCompareMask) X(vkCmdSetDepthBias) X(vkCmdSetDepthBounds) X(vkCmdSetLineWidth) \
	X(vkCmdFillBuffer) X(vkCmdSetEvent) X(vkCmdResetEvent) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) \
	X(vkCmdWriteTimestamp) X(vkCmdCopyQueryPoolResults) X(vkCmdEndRenderPass) X(vkCmdNextSubpass) X(vkCmdEndConditionalRenderingEXT)

#define OTHER_COMMANDS(X) \
	X(vkCmdPushConstants) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdSetViewport) X(vkCmdSetScissor) \
	X(vkCmdSetBlendConstants) X(vkCmdCopyBuffer) X(vkCmdCopyImage) X(vkCmdBlitImage) X(vkCmdResolveImage) X(vkCmdCopyBufferToImage) \
	X(vkCmdCopyImageToBuffer) X(vkCmdUpdateBuffer) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdClearAttachments) \
	X(vkCmdPipelineBarrier) X(vkCmdBeginRenderPass) X(vkCmdPipelineBarrier2KHR) X(vkCmdSetEvent2KHR) X(vkCmdWaitEvents) \
	X(vkCmdWaitEvents2KHR) X(vkCmdDrawMultiEXT) X(vkCmdDrawMultiIndexedEXT) X(vkCmdBeginConditionalRenderingEXT) \
	X(vkCmdInsertDebugUtilsLabelEXT) X(vkUpdateDescriptorSets) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) \
	X(vkQueueSubmit) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) X(vkResetCommandPool) X(vkDestroyCommandPool) \
	X(vkDeviceWaitIdle) X(vkQueueWaitIdle) X(vkDestroyDevice) X(vkResetDescriptorPool) X(vkFreeDescriptorSets) X(vkDestroyDescriptorPool) \
	X(vkDestroyImageView) X(vkDestroyBufferView) X(vkDestroyImage) X(vkDestroyBuffer) X(vkDestroyFramebuffer) X(vkDestroyPipeline) \
	X(vkDestroySampler) X(vkDestroyRenderPass) X(vkDestroyEvent) X(vkDestroyQueryPool) X(vkGetDeviceProcAddr) X(vkDestroyFence) X(vkResetFences) \
	X(vkCreateDescriptorPool) X(vkDestroyDescriptorSetLayout) X(vkDestroyPipelineLayout) X(vkFreeMemory) \
	X(vkCreateImage) X(vkCreateBuffer) X(vkBindImageMemory) X(vkBindBufferMemory) X(vkAllocateMemory) \
	X(vkCreateImageView) X(vkCreateBufferView) X(vkCreateSampler)

#define X(n) PFN_##n r_##n = nullptr;
	SIMPLE_COMMANDS(X)
	OTHER_COMMANDS(X)
#undef X

	int group_of(void* real)
	{
		for (void* p : {static_cast<void*>(&r_vkCmdBeginQuery), static_cast<void*>(&r_vkCmdEndQuery), static_cast<void*>(&r_vkCmdResetQueryPool), static_cast<void*>(&r_vkCmdCopyQueryPoolResults)})
			if (p == real)
				return 2;
		if (real == &r_vkCmdSetEvent || real == &r_vkCmdResetEvent)
			return 4;
		if (real == &r_vkCmdFillBuffer || real == &r_vkCmdDispatch)
			return 8;
		return 16;
	}

	// ---- Commands with arrays ----
	VKAPI_ATTR void VKAPI_CALL q_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages, u32 offset, u32 size, const void* values)
	{
		if (!queue_it())
			return r_vkCmdPushConstants(cb, layout, stages, offset, size, values);
		struct A { VkCommandBuffer cb; VkPipelineLayout layout; VkShaderStageFlags stages; u32 offset, size; const void* values; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdPushConstants(a.cb, a.layout, a.stages, a.offset, a.size, a.values); }, room<A>(1) + room<u8>(size));
		A* a = w.one<A>();
		*a = {cb, layout, stages, offset, size, w.arr(static_cast<const u8*>(values), size)};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout, u32 first, u32 count, const VkDescriptorSet* sets, u32 dyn_count, const u32* dyn)
	{
		if (!queue_it())
			return r_vkCmdBindDescriptorSets(cb, point, layout, first, count, sets, dyn_count, dyn);
		struct A { VkCommandBuffer cb; VkPipelineBindPoint point; VkPipelineLayout layout; u32 first, count; const VkDescriptorSet* sets; u32 dyn_count; const u32* dyn; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdBindDescriptorSets(a.cb, a.point, a.layout, a.first, a.count, a.sets, a.dyn_count, a.dyn); }, room<A>(1) + room<VkDescriptorSet>(count) + room<u32>(dyn_count));
		A* a = w.one<A>();
		*a = {cb, point, layout, first, count, w.arr(sets, count), dyn_count, nullptr};
		a->dyn = w.arr(dyn, dyn_count);
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdBindVertexBuffers(VkCommandBuffer cb, u32 first, u32 count, const VkBuffer* buffers, const VkDeviceSize* offsets)
	{
		if (!queue_it())
			return r_vkCmdBindVertexBuffers(cb, first, count, buffers, offsets);
		struct A { VkCommandBuffer cb; u32 first, count; const VkBuffer* buffers; const VkDeviceSize* offsets; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdBindVertexBuffers(a.cb, a.first, a.count, a.buffers, a.offsets); }, room<A>(1) + room<VkBuffer>(count) + room<VkDeviceSize>(count));
		A* a = w.one<A>();
		*a = {cb, first, count, w.arr(buffers, count), nullptr};
		a->offsets = w.arr(offsets, count);
	}

	// (cb, first, count, array)
	template <typename T, void (VKAPI_PTR** Real)(VkCommandBuffer, u32, u32, const T*)>
	VKAPI_ATTR void VKAPI_CALL q_range(VkCommandBuffer cb, u32 first, u32 count, const T* items)
	{
		if (!queue_it())
			return (*Real)(cb, first, count, items);
		struct A { VkCommandBuffer cb; u32 first, count; const T* items; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); (*Real)(a.cb, a.first, a.count, a.items); }, room<A>(1) + room<T>(count));
		A* a = w.one<A>();
		*a = {cb, first, count, w.arr(items, count)};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdSetBlendConstants(VkCommandBuffer cb, const float c[4])
	{
		if (!queue_it())
			return r_vkCmdSetBlendConstants(cb, c);
		struct A { VkCommandBuffer cb; float c[4]; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdSetBlendConstants(a.cb, a.c); }, room<A>(1));
		*w.one<A>() = {cb, {c[0], c[1], c[2], c[3]}};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, u32 count, const VkBufferCopy* regions)
	{
		if (!queue_it())
			return r_vkCmdCopyBuffer(cb, src, dst, count, regions);
		struct A { VkCommandBuffer cb; VkBuffer src, dst; u32 count; const VkBufferCopy* regions; };
		const u64 bytes = room<A>(1) + room<VkBufferCopy>(count);
		if (bytes > max_packet)
			return g_stats.direct++, on_worker([&] { return r_vkCmdCopyBuffer(cb, src, dst, count, regions); });
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdCopyBuffer(a.cb, a.src, a.dst, a.count, a.regions); }, bytes);
		A* a = w.one<A>();
		*a = {cb, src, dst, count, w.arr(regions, count)};
	}

	// (cb, src image, layout, dst image, layout, count, regions[, filter])
	VKAPI_ATTR void VKAPI_CALL q_vkCmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 count, const VkImageCopy* regions)
	{
		if (!queue_it())
			return r_vkCmdCopyImage(cb, src, sl, dst, dl, count, regions);
		struct A { VkCommandBuffer cb; VkImage src, dst; VkImageLayout sl, dl; u32 count; const VkImageCopy* regions; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdCopyImage(a.cb, a.src, a.sl, a.dst, a.dl, a.count, a.regions); }, room<A>(1) + room<VkImageCopy>(count));
		A* a = w.one<A>();
		*a = {cb, src, dst, sl, dl, count, w.arr(regions, count)};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdResolveImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 count, const VkImageResolve* regions)
	{
		if (!queue_it())
			return r_vkCmdResolveImage(cb, src, sl, dst, dl, count, regions);
		struct A { VkCommandBuffer cb; VkImage src, dst; VkImageLayout sl, dl; u32 count; const VkImageResolve* regions; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdResolveImage(a.cb, a.src, a.sl, a.dst, a.dl, a.count, a.regions); }, room<A>(1) + room<VkImageResolve>(count));
		A* a = w.one<A>();
		*a = {cb, src, dst, sl, dl, count, w.arr(regions, count)};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkImage dst, VkImageLayout dl, u32 count, const VkImageBlit* regions, VkFilter filter)
	{
		if (!queue_it())
			return r_vkCmdBlitImage(cb, src, sl, dst, dl, count, regions, filter);
		struct A { VkCommandBuffer cb; VkImage src, dst; VkImageLayout sl, dl; u32 count; const VkImageBlit* regions; VkFilter filter; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdBlitImage(a.cb, a.src, a.sl, a.dst, a.dl, a.count, a.regions, a.filter); }, room<A>(1) + room<VkImageBlit>(count));
		A* a = w.one<A>();
		*a = {cb, src, dst, sl, dl, count, w.arr(regions, count), filter};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout dl, u32 count, const VkBufferImageCopy* regions)
	{
		if (!queue_it())
			return r_vkCmdCopyBufferToImage(cb, src, dst, dl, count, regions);
		struct A { VkCommandBuffer cb; VkBuffer src; VkImage dst; VkImageLayout dl; u32 count; const VkBufferImageCopy* regions; };
		const u64 bytes = room<A>(1) + room<VkBufferImageCopy>(count);
		if (bytes > max_packet)
			return g_stats.direct++, on_worker([&] { return r_vkCmdCopyBufferToImage(cb, src, dst, dl, count, regions); });
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdCopyBufferToImage(a.cb, a.src, a.dst, a.dl, a.count, a.regions); }, bytes);
		A* a = w.one<A>();
		*a = {cb, src, dst, dl, count, w.arr(regions, count)};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout sl, VkBuffer dst, u32 count, const VkBufferImageCopy* regions)
	{
		if (!queue_it())
			return r_vkCmdCopyImageToBuffer(cb, src, sl, dst, count, regions);
		struct A { VkCommandBuffer cb; VkImage src; VkImageLayout sl; VkBuffer dst; u32 count; const VkBufferImageCopy* regions; };
		const u64 bytes = room<A>(1) + room<VkBufferImageCopy>(count);
		if (bytes > max_packet)
			return g_stats.direct++, on_worker([&] { return r_vkCmdCopyImageToBuffer(cb, src, sl, dst, count, regions); });
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdCopyImageToBuffer(a.cb, a.src, a.sl, a.dst, a.count, a.regions); }, bytes);
		A* a = w.one<A>();
		*a = {cb, src, sl, dst, count, w.arr(regions, count)};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdUpdateBuffer(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize offset, VkDeviceSize size, const void* data)
	{
		if (!queue_it())
			return r_vkCmdUpdateBuffer(cb, dst, offset, size, data);
		struct A { VkCommandBuffer cb; VkBuffer dst; VkDeviceSize offset, size; const void* data; }; // size <= 65536 by the spec
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdUpdateBuffer(a.cb, a.dst, a.offset, a.size, a.data); }, room<A>(1) + room<u8>(size));
		A* a = w.one<A>();
		*a = {cb, dst, offset, size, w.arr(static_cast<const u8*>(data), size)};
	}

	template <typename V, void (VKAPI_PTR** Real)(VkCommandBuffer, VkImage, VkImageLayout, const V*, u32, const VkImageSubresourceRange*)>
	VKAPI_ATTR void VKAPI_CALL q_clear_image(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const V* value, u32 count, const VkImageSubresourceRange* ranges)
	{
		if (!queue_it())
			return (*Real)(cb, image, layout, value, count, ranges);
		struct A { VkCommandBuffer cb; VkImage image; VkImageLayout layout; V value; u32 count; const VkImageSubresourceRange* ranges; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); (*Real)(a.cb, a.image, a.layout, &a.value, a.count, a.ranges); }, room<A>(1) + room<VkImageSubresourceRange>(count));
		A* a = w.one<A>();
		*a = {cb, image, layout, *value, count, w.arr(ranges, count)};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdClearAttachments(VkCommandBuffer cb, u32 count, const VkClearAttachment* att, u32 rect_count, const VkClearRect* rects)
	{
		if (!queue_it())
			return r_vkCmdClearAttachments(cb, count, att, rect_count, rects);
		struct A { VkCommandBuffer cb; u32 count; const VkClearAttachment* att; u32 rect_count; const VkClearRect* rects; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdClearAttachments(a.cb, a.count, a.att, a.rect_count, a.rects); }, room<A>(1) + room<VkClearAttachment>(count) + room<VkClearRect>(rect_count));
		A* a = w.one<A>();
		*a = {cb, count, w.arr(att, count), rect_count, nullptr};
		a->rects = w.arr(rects, rect_count);
	}

	template <typename T>
	bool chained(const T* items, u32 count)
	{
		for (u32 i = 0; i < count; i++)
			if (items[i].pNext)
				return true;
		return false;
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags flags, u32 nm, const VkMemoryBarrier* m, u32 nb, const VkBufferMemoryBarrier* b, u32 ni, const VkImageMemoryBarrier* im)
	{
		if (!queue_it())
			return r_vkCmdPipelineBarrier(cb, src, dst, flags, nm, m, nb, b, ni, im);
		struct A { VkCommandBuffer cb; VkPipelineStageFlags src, dst; VkDependencyFlags flags; u32 nm, nb, ni; const VkMemoryBarrier* m; const VkBufferMemoryBarrier* b; const VkImageMemoryBarrier* im; };
		const u64 bytes = room<A>(1) + room<VkMemoryBarrier>(nm) + room<VkBufferMemoryBarrier>(nb) + room<VkImageMemoryBarrier>(ni);
		if (bytes > max_packet || chained(m, nm) || chained(b, nb) || chained(im, ni))
			return g_stats.direct++, on_worker([&] { return r_vkCmdPipelineBarrier(cb, src, dst, flags, nm, m, nb, b, ni, im); });
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdPipelineBarrier(a.cb, a.src, a.dst, a.flags, a.nm, a.m, a.nb, a.b, a.ni, a.im); }, bytes);
		A* a = w.one<A>();
		*a = {cb, src, dst, flags, nm, nb, ni, nullptr, nullptr, nullptr};
		a->m = w.arr(m, nm);
		a->b = w.arr(b, nb);
		a->im = w.arr(im, ni);
		if (uwp_vkrec_sync & 32) [[unlikely]]
			g_sync_next = true;
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
	{
		if (!queue_it())
			return r_vkCmdBeginRenderPass(cb, info, contents);
		if (info->pNext)
			return g_stats.direct++, on_worker([&] { return r_vkCmdBeginRenderPass(cb, info, contents); });
		struct A { VkCommandBuffer cb; VkRenderPassBeginInfo info; VkSubpassContents contents; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdBeginRenderPass(a.cb, &a.info, a.contents); }, room<A>(1) + room<VkClearValue>(info->clearValueCount));
		A* a = w.one<A>();
		*a = {cb, *info, contents};
		a->info.pClearValues = w.arr(info->pClearValues, info->clearValueCount);
	}

	bool dep_ok(const VkDependencyInfo& i)
	{
		return !i.pNext && !chained(i.pMemoryBarriers, i.memoryBarrierCount) && !chained(i.pBufferMemoryBarriers, i.bufferMemoryBarrierCount) && !chained(i.pImageMemoryBarriers, i.imageMemoryBarrierCount);
	}

	u64 dep_room(const VkDependencyInfo& i)
	{
		return room<VkMemoryBarrier2>(i.memoryBarrierCount) + room<VkBufferMemoryBarrier2>(i.bufferMemoryBarrierCount) + room<VkImageMemoryBarrier2>(i.imageMemoryBarrierCount);
	}

	void dep_copy(writer& w, VkDependencyInfo& to, const VkDependencyInfo& from)
	{
		to = from;
		to.pMemoryBarriers = w.arr(from.pMemoryBarriers, from.memoryBarrierCount);
		to.pBufferMemoryBarriers = w.arr(from.pBufferMemoryBarriers, from.bufferMemoryBarrierCount);
		to.pImageMemoryBarriers = w.arr(from.pImageMemoryBarriers, from.imageMemoryBarrierCount);
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdPipelineBarrier2KHR(VkCommandBuffer cb, const VkDependencyInfo* info)
	{
		if (!queue_it())
			return r_vkCmdPipelineBarrier2KHR(cb, info);
		if (!dep_ok(*info))
			return g_stats.direct++, on_worker([&] { return r_vkCmdPipelineBarrier2KHR(cb, info); });
		struct A { VkCommandBuffer cb; VkDependencyInfo info; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdPipelineBarrier2KHR(a.cb, &a.info); }, room<A>(1) + dep_room(*info));
		A* a = w.one<A>();
		a->cb = cb;
		dep_copy(w, a->info, *info);
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdSetEvent2KHR(VkCommandBuffer cb, VkEvent event, const VkDependencyInfo* info)
	{
		if (!queue_it())
			return r_vkCmdSetEvent2KHR(cb, event, info);
		if (!dep_ok(*info))
			return g_stats.direct++, on_worker([&] { return r_vkCmdSetEvent2KHR(cb, event, info); });
		struct A { VkCommandBuffer cb; VkEvent event; VkDependencyInfo info; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdSetEvent2KHR(a.cb, a.event, &a.info); }, room<A>(1) + dep_room(*info));
		A* a = w.one<A>();
		a->cb = cb;
		a->event = event;
		dep_copy(w, a->info, *info);
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdWaitEvents2KHR(VkCommandBuffer cb, u32 count, const VkEvent* events, const VkDependencyInfo* infos)
	{
		if (queue_it())
			return g_stats.direct++, on_worker([&] { r_vkCmdWaitEvents2KHR(cb, count, events, infos); });
		r_vkCmdWaitEvents2KHR(cb, count, events, infos);
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdWaitEvents(VkCommandBuffer cb, u32 count, const VkEvent* events, VkPipelineStageFlags src, VkPipelineStageFlags dst, u32 nm, const VkMemoryBarrier* m, u32 nb, const VkBufferMemoryBarrier* b, u32 ni, const VkImageMemoryBarrier* im)
	{
		if (queue_it())
			return g_stats.direct++, on_worker([&] { r_vkCmdWaitEvents(cb, count, events, src, dst, nm, m, nb, b, ni, im); });
		r_vkCmdWaitEvents(cb, count, events, src, dst, nm, m, nb, b, ni, im);
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdDrawMultiEXT(VkCommandBuffer cb, u32 count, const VkMultiDrawInfoEXT* draws, u32 instances, u32 first_instance, u32 stride)
	{
		if (!queue_it())
			return r_vkCmdDrawMultiEXT(cb, count, draws, instances, first_instance, stride);
		struct A { VkCommandBuffer cb; u32 count; const VkMultiDrawInfoEXT* draws; u32 instances, first_instance, stride; };
		const u64 bytes = room<A>(1) + room<u8>(u64{count} * stride);
		if (bytes > max_packet)
			return g_stats.direct++, on_worker([&] { return r_vkCmdDrawMultiEXT(cb, count, draws, instances, first_instance, stride); });
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdDrawMultiEXT(a.cb, a.count, a.draws, a.instances, a.first_instance, a.stride); }, bytes);
		A* a = w.one<A>();
		*a = {cb, count, reinterpret_cast<const VkMultiDrawInfoEXT*>(w.arr(reinterpret_cast<const u8*>(draws), u64{count} * stride)), instances, first_instance, stride};
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdDrawMultiIndexedEXT(VkCommandBuffer cb, u32 count, const VkMultiDrawIndexedInfoEXT* draws, u32 instances, u32 first_instance, u32 stride, const int32_t* vertex_offset)
	{
		if (!queue_it())
			return r_vkCmdDrawMultiIndexedEXT(cb, count, draws, instances, first_instance, stride, vertex_offset);
		struct A { VkCommandBuffer cb; u32 count; const VkMultiDrawIndexedInfoEXT* draws; u32 instances, first_instance, stride; const int32_t* vertex_offset; };
		const u64 bytes = room<A>(1) + room<u8>(u64{count} * stride) + room<int32_t>(1);
		if (bytes > max_packet)
			return g_stats.direct++, on_worker([&] { return r_vkCmdDrawMultiIndexedEXT(cb, count, draws, instances, first_instance, stride, vertex_offset); });
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkCmdDrawMultiIndexedEXT(a.cb, a.count, a.draws, a.instances, a.first_instance, a.stride, a.vertex_offset); }, bytes);
		A* a = w.one<A>();
		*a = {cb, count, reinterpret_cast<const VkMultiDrawIndexedInfoEXT*>(w.arr(reinterpret_cast<const u8*>(draws), u64{count} * stride)), instances, first_instance, stride, nullptr};
		a->vertex_offset = w.arr(vertex_offset, vertex_offset ? 1 : 0);
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdBeginConditionalRenderingEXT(VkCommandBuffer cb, const VkConditionalRenderingBeginInfoEXT* info)
	{
		if (queue_it())
			return g_stats.direct++, on_worker([&] { r_vkCmdBeginConditionalRenderingEXT(cb, info); });
		r_vkCmdBeginConditionalRenderingEXT(cb, info);
	}

	VKAPI_ATTR void VKAPI_CALL q_vkCmdInsertDebugUtilsLabelEXT(VkCommandBuffer cb, const VkDebugUtilsLabelEXT* info)
	{
		if (queue_it())
			return g_stats.direct++, on_worker([&] { r_vkCmdInsertDebugUtilsLabelEXT(cb, info); });
		r_vkCmdInsertDebugUtilsLabelEXT(cb, info);
	}

	// ---- Descriptor sets ----
	bool is_image_type(VkDescriptorType t)
	{
		return t == VK_DESCRIPTOR_TYPE_SAMPLER || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
	}

	bool is_texel_type(VkDescriptorType t)
	{
		return t == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
	}

	VKAPI_ATTR void VKAPI_CALL q_vkUpdateDescriptorSets(VkDevice dev, u32 nw, const VkWriteDescriptorSet* writes, u32 nc, const VkCopyDescriptorSet* copies)
	{
		if (!queue_it())
			return r_vkUpdateDescriptorSets(dev, nw, writes, nc, copies);
		g_device = dev;

		if (uwp_vkrec_stress) [[unlikely]]
		{
			static u32 s_n = 0;
			if (++s_n % 16 == 0)
			{
				if (uwp_vkrec_stress == 2)
					drain();
				const VkDescriptorPoolSize sizes[2]{{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 256}};
				VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 16, 2, sizes};
				VkDescriptorPool pool = VK_NULL_HANDLE;
				if (r_vkCreateDescriptorPool(dev, &info, nullptr, &pool) == VK_SUCCESS)
					r_vkDestroyDescriptorPool(dev, pool, nullptr);
			}
		}

		struct A { VkDevice dev; u32 nw, nc; const VkWriteDescriptorSet* writes; const VkCopyDescriptorSet* copies; };
		u64 bytes = room<A>(1) + room<VkWriteDescriptorSet>(nw) + room<VkCopyDescriptorSet>(nc);
		bool plain = !chained(writes, nw) && !chained(copies, nc);
		for (u32 i = 0; i < nw; i++)
		{
			const auto& x = writes[i];
			bytes += is_image_type(x.descriptorType) ? room<VkDescriptorImageInfo>(x.descriptorCount) : is_texel_type(x.descriptorType) ? room<VkBufferView>(x.descriptorCount) : room<VkDescriptorBufferInfo>(x.descriptorCount);
		}
		if (!plain || bytes > max_packet)
			return g_stats.direct++, on_worker([&] { return r_vkUpdateDescriptorSets(dev, nw, writes, nc, copies); });

		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkUpdateDescriptorSets(a.dev, a.nw, a.writes, a.nc, a.copies); }, bytes);
		A* a = w.one<A>();
		VkWriteDescriptorSet* out = w.arr(writes, nw);
		g_sync_next = !!(uwp_vkrec_sync & 128);
		*a = {dev, nw, nc, out, nullptr};
		a->copies = w.arr(copies, nc);
		for (u32 i = 0; i < nw; i++)
		{
			auto& x = out[i];
			if (is_image_type(x.descriptorType))
				x.pImageInfo = w.arr(x.pImageInfo, x.descriptorCount);
			else if (is_texel_type(x.descriptorType))
				x.pTexelBufferView = w.arr(x.pTexelBufferView, x.descriptorCount);
			else
				x.pBufferInfo = w.arr(x.pBufferInfo, x.descriptorCount);
		}
	}

	// ---- Command buffer life cycle: the pool belongs to the worker while it plays, so these go through the ring as well ----
	VKAPI_ATTR VkResult VKAPI_CALL q_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* info)
	{
		if (!queue_it())
			return r_vkBeginCommandBuffer(cb, info);
		if (info->pNext)
			return g_stats.direct++, on_worker([&] { return r_vkBeginCommandBuffer(cb, info); });
		struct A { VkCommandBuffer cb; VkCommandBufferUsageFlags flags; };
		writer w([](void* d)
		{
			auto& a = *static_cast<A*>(d);
			VkCommandBufferInheritanceInfo inherit{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
			VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, a.flags, &inherit};
			r_vkBeginCommandBuffer(a.cb, &begin);
		}, room<A>(1));
		*w.one<A>() = {cb, info->flags};
		g_sync_next = !!(uwp_vkrec_sync & 64);
		return VK_SUCCESS;
	}

	VKAPI_ATTR VkResult VKAPI_CALL q_vkEndCommandBuffer(VkCommandBuffer cb)
	{
		// The submit comes right after it: take the real answer
		if (!queue_it())
			return r_vkEndCommandBuffer(cb);
		if (uwp_vkrec_sync & 256) [[unlikely]] // test: as it was before, freezes EDF 2025
			return drain(), r_vkEndCommandBuffer(cb);
		return on_worker([&] { return r_vkEndCommandBuffer(cb); });
	}

	VKAPI_ATTR VkResult VKAPI_CALL q_vkResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags flags)
	{
		if (!queue_it())
			return r_vkResetCommandBuffer(cb, flags);
		struct A { VkCommandBuffer cb; VkCommandBufferResetFlags flags; };
		writer w([](void* d) { auto& a = *static_cast<A*>(d); r_vkResetCommandBuffer(a.cb, a.flags); }, room<A>(1));
		g_sync_next = !!(uwp_vkrec_sync & 64);
		*w.one<A>() = {cb, flags};
		return VK_SUCCESS;
	}

	VKAPI_ATTR VkResult VKAPI_CALL q_vkQueueSubmit(VkQueue queue, u32 count, const VkSubmitInfo* infos, VkFence fence)
	{
		if (is_owner())
		{
			drain();
			// Nothing is under way here: the place to switch over
			if (const bool want = uwp_vkrec_want && g_worker; want != g_active.load(std::memory_order_relaxed))
				g_active = want;
		}
		const u32 n = g_submit_n.fetch_add(1);
		AcquireSRWLockExclusive(&g_submit_lock);
		g_submits[n % 8] = {fence, now_us(), 0, false};
		ReleaseSRWLockExclusive(&g_submit_lock);
		VkResult result = VK_SUCCESS;
		if ((uwp_vkrec_sync & 512) && is_owner() && g_active.load(std::memory_order_relaxed)) [[unlikely]]
		{
			struct A { VkQueue queue; u32 count; const VkSubmitInfo* infos; VkFence fence; VkResult* result; };
			{
				writer w([](void* d) { auto& a = *static_cast<A*>(d); *a.result = r_vkQueueSubmit(a.queue, a.count, a.infos, a.fence); }, room<A>(1));
				*w.one<A>() = {queue, count, infos, fence, &result};
			}
			drain();
		}
		else
			result = r_vkQueueSubmit(queue, count, infos, fence);
		g_submits[n % 8].end = now_us();
		return result;
	}

	VKAPI_ATTR void VKAPI_CALL q_vkDestroyFence(VkDevice dev, VkFence fence, const VkAllocationCallbacks* alloc)
	{
		forget_fences(1, &fence);
		r_vkDestroyFence(dev, fence, alloc);
	}

	VKAPI_ATTR VkResult VKAPI_CALL q_vkResetFences(VkDevice dev, u32 count, const VkFence* fences)
	{
		forget_fences(count, fences);
		return r_vkResetFences(dev, count, fences);
	}

	// ---- Calls that need the worker to be done first ----
	template <typename F, F* Real>
	struct drained;

	template <typename R, typename... A, R (VKAPI_PTR** Real)(A...)>
	struct drained<R (VKAPI_PTR*)(A...), Real>
	{
		static VKAPI_ATTR R VKAPI_CALL call(A... a)
		{
			drain_if_owner();
			return (*Real)(a...);
		}
	};

	// The same for calls that make resources (test, only with vkrec_sync 2048)
	template <typename F, F* Real>
	struct drained_make;

	template <typename R, typename... A, R (VKAPI_PTR** Real)(A...)>
	struct drained_make<R (VKAPI_PTR*)(A...), Real>
	{
		static VKAPI_ATTR R VKAPI_CALL call(A... a)
		{
			if (uwp_vkrec_sync & 2048) [[unlikely]]
				drain_if_owner();
			return (*Real)(a...);
		}
	};

	void* replacement(const char* name);

	VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL q_vkGetDeviceProcAddr(VkDevice dev, const char* name)
	{
		const auto fn = r_vkGetDeviceProcAddr(dev, name);
		if (fn)
			if (void* mine = replacement(name))
				return reinterpret_cast<PFN_vkVoidFunction>(mine);
		return fn;
	}

	struct entry { const char* name; void* mine; void** real; };

#define S(n) {#n, reinterpret_cast<void*>(&simple<PFN_##n, &r_##n>::call), reinterpret_cast<void**>(&r_##n)},
#define Q(n) {#n, reinterpret_cast<void*>(&q_##n), reinterpret_cast<void**>(&r_##n)},
#define D(n) {#n, reinterpret_cast<void*>(&drained<PFN_##n, &r_##n>::call), reinterpret_cast<void**>(&r_##n)},
#define M(n) {#n, reinterpret_cast<void*>(&drained_make<PFN_##n, &r_##n>::call), reinterpret_cast<void**>(&r_##n)},
#define T(n, ...) {#n, reinterpret_cast<void*>(&__VA_ARGS__), reinterpret_cast<void**>(&r_##n)},
	const entry g_entries[]
	{
		SIMPLE_COMMANDS(S)
		Q(vkCmdPushConstants) Q(vkCmdBindDescriptorSets) Q(vkCmdBindVertexBuffers)
		T(vkCmdSetViewport, q_range<VkViewport, &r_vkCmdSetViewport>) T(vkCmdSetScissor, q_range<VkRect2D, &r_vkCmdSetScissor>)
		Q(vkCmdSetBlendConstants) Q(vkCmdCopyBuffer) Q(vkCmdCopyImage) Q(vkCmdBlitImage) Q(vkCmdResolveImage)
		Q(vkCmdCopyBufferToImage) Q(vkCmdCopyImageToBuffer) Q(vkCmdUpdateBuffer)
		T(vkCmdClearColorImage, q_clear_image<VkClearColorValue, &r_vkCmdClearColorImage>)
		T(vkCmdClearDepthStencilImage, q_clear_image<VkClearDepthStencilValue, &r_vkCmdClearDepthStencilImage>)
		Q(vkCmdClearAttachments) Q(vkCmdPipelineBarrier) Q(vkCmdBeginRenderPass) Q(vkCmdPipelineBarrier2KHR) Q(vkCmdSetEvent2KHR)
		Q(vkCmdWaitEvents) Q(vkCmdWaitEvents2KHR) Q(vkCmdDrawMultiEXT) Q(vkCmdDrawMultiIndexedEXT)
		Q(vkCmdBeginConditionalRenderingEXT) Q(vkCmdInsertDebugUtilsLabelEXT)
		Q(vkUpdateDescriptorSets) Q(vkBeginCommandBuffer) Q(vkEndCommandBuffer) Q(vkResetCommandBuffer) Q(vkQueueSubmit) Q(vkGetDeviceProcAddr) Q(vkDestroyFence) Q(vkResetFences)
		D(vkAllocateCommandBuffers) D(vkFreeCommandBuffers) D(vkResetCommandPool) D(vkDestroyCommandPool) D(vkDeviceWaitIdle)
		D(vkQueueWaitIdle) D(vkDestroyDevice) D(vkResetDescriptorPool) D(vkFreeDescriptorSets) D(vkDestroyDescriptorPool)
		D(vkDestroyImageView) D(vkDestroyBufferView) D(vkDestroyImage) D(vkDestroyBuffer) D(vkDestroyFramebuffer) D(vkDestroyPipeline)
		D(vkDestroySampler) D(vkDestroyRenderPass) D(vkDestroyEvent) D(vkDestroyQueryPool)
		D(vkCreateDescriptorPool) D(vkDestroyDescriptorSetLayout) D(vkDestroyPipelineLayout) D(vkFreeMemory)
		M(vkCreateImage) M(vkCreateBuffer) M(vkBindImageMemory) M(vkBindBufferMemory) M(vkAllocateMemory)
		M(vkCreateImageView) M(vkCreateBufferView) M(vkCreateSampler)
	};
#undef S
#undef Q
#undef D
#undef M
#undef T

	void* replacement(const char* name)
	{
		for (const auto& e : g_entries)
			if (*e.real && std::strcmp(e.name, name) == 0)
				return e.mine;
		return nullptr;
	}
}

// vkshim.cpp, once the driver's functions are known: put ours in between
void uwp_vkrec_install()
{
	for (const auto& e : g_entries)
	{
		*e.real = nullptr;
		for (size_t i = 0; i < uwp_vk_count; i++)
		{
			if (std::strcmp(uwp_vk_names[i], e.name) == 0 && uwp_vk_ptrs[i])
			{
				*e.real = uwp_vk_ptrs[i];
				uwp_vk_ptrs[i] = e.mine;
				break;
			}
		}
	}
}

extern "C"
{
	// The calling thread is the one that records from now on (RSX thread). Starts the worker once.
	void uwp_vkrec_begin()
	{
		if (!g_ring)
		{
			g_ring = static_cast<u8*>(VirtualAlloc(nullptr, ring_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
			g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (g_ring && g_wake)
				g_worker = CreateThread(nullptr, 1 << 20, worker, nullptr, 0, &g_worker_id);
			if (g_worker)
				SetThreadPriority(g_worker, THREAD_PRIORITY_ABOVE_NORMAL);
		}
		g_owner = thread_id(); // switched on at its first submit
		g_owner_csr = _mm_getcsr();
	}

	// The recording thread is done (game closed): everything played, direct calls from here on
	void uwp_vkrec_end()
	{
		if (!is_owner())
			return;
		drain();
		g_active = false;
		g_owner = 0;
	}

	// RSX thread
	uwp_vkrec_stats uwp_vkrec_get()
	{
		uwp_vkrec_stats s = g_stats;
		s.foreign = g_foreign.load();
		FILETIME a, b, k, u;
		if (g_worker && GetThreadTimes(g_worker, &a, &b, &k, &u))
			s.worker_us = (((u64{k.dwHighDateTime} << 32) | k.dwLowDateTime) + ((u64{u.dwHighDateTime} << 32) | u.dwLowDateTime)) / 10;
		return s;
	}

	// Error reports, on the thread that failed: the command being played, its first words and the ones before it
	int uwp_vkrec_describe(uint64_t* fns, uint64_t* words, int count)
	{
		if (GetCurrentThreadId() != g_worker_id || !g_playing)
			return 0;
		for (int i = 0; i < 16; i++)
			fns[i] = reinterpret_cast<uint64_t>(g_played[(g_played_n - 1 - i) % 16]);
		packet* const p = g_playing;
		const int n = static_cast<int>((p->size - sizeof(packet)) / 8);
		std::memcpy(words, p + 1, 8 * (n < count ? n : count));
		return n < count ? n : count;
	}

	// Freeze reports: the last submits, newest first. state: 0 = the chip is done, 1 = not done, -1 = unknown. Returns how many
	int uwp_vkrec_submits(int* state, uint64_t* age_us, uint64_t* took_us, int count)
	{
		static const auto fence_status = []() -> PFN_vkGetFenceStatus
		{
			for (size_t i = 0; i < uwp_vk_count; i++)
				if (std::strcmp(uwp_vk_names[i], "vkGetFenceStatus") == 0)
					return reinterpret_cast<PFN_vkGetFenceStatus>(uwp_vk_ptrs[i]);
			return nullptr;
		}();
		AcquireSRWLockExclusive(&g_submit_lock);
		const u32 n = g_submit_n.load();
		const u64 now = now_us();
		int i = 0;
		for (; i < count && i < 8 && static_cast<u32>(i) < n; i++)
		{
			const submit_note s = g_submits[(n - 1 - i) % 8];
			state[i] = s.over ? 0 : s.fence && g_device && fence_status ? fence_status(g_device, s.fence) : -1;
			age_us[i] = now - s.start;
			took_us[i] = s.end ? s.end - s.start : 0;
		}
		ReleaseSRWLockExclusive(&g_submit_lock);
		return i;
	}

	int uwp_vkrec_on()
	{
		return g_active.load();
	}
}
