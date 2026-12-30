#pragma once

#include "util/types.hpp"
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/Host/MM.h"

#include "context_accessors.define.h"

#ifdef RPCS3_UWP
extern "C" void uwp_vkrec_copies_done(); // uwp/vkshim/vkrec.cpp
#endif

namespace rsx
{
	namespace util
	{
		template <bool FlushDMA, bool FlushPipe>
		static void write_gcm_label(context* ctx, u32 type, u32 address, u32 data)
		{
			// Ensure atomic seq-cst memory ordering for FIFO GET updates
			atomic_fence_seq_cst();

			const bool is_flip_sema = (address == (ctx->fw.label_addr + 0x10) || address == (RSX(ctx)->device_addr + 0x30));
			if (!is_flip_sema)
			{
				// First, queue the GPU work. If it flushes the queue for us, the following routines will be faster.
				const bool handled = RSX(ctx)->get_backend_config().supports_host_gpu_labels && RSX(ctx)->renderer()->release_GCM_label(type, address, data);

				if (vm::_ref<RsxSemaphore>(address) == data)
				{
					// It's a no-op to write the same value (although there is a delay in real-hw so it's more accurate to allow GPU label in this case)
					// There is no possible way for the guest to know that the label has been processed so we can skip MM sync here.
					return;
				}

				if constexpr (FlushDMA || FlushPipe)
				{
					if constexpr (FlushDMA)
					{
						// Release op must be acoompanied by MM flush.
						// FlushPipe implicitly does a MM flush but FlushDMA does not. Trigger the flush here
						rsx::mm_flush();

						// If the backend handled the request, this call will basically be a NOP
						g_fxo->get<rsx::dma_manager>().sync();
					}

					if constexpr (FlushPipe)
					{
						// Syncronization point, may be associated with memory changes without actually changing addresses
						ctx->graphics_state |= rsx::pipeline_state::fragment_program_needs_rehash;

						// Manually flush the pipeline.
						// It is possible to stream report writes using the host GPU, but that generates too much submit traffic.
						RSX(ctx)->sync();
					}
				}

				if (handled)
				{
					// Backend will handle it, nothing to write.
					return;
				}
			}

#ifdef RPCS3_UWP
			uwp_vkrec_copies_done();
#endif
			vm::write<atomic_t<RsxSemaphore>>(address, data);
		}
	}
}

#include "context_accessors.undef.h"
