// D3D12 object accounting for the Xbox (no PIX or debug layer in a UWP title): patches the D3D12
// device's vtable so every resource, heap, descriptor heap, pipeline state and command object
// Dozen creates is counted while it lives. On the console D3D12 memory comes out of the same 5 GB
// as everything else, and shows up only as anonymous private allocations in VirtualQuery.

#define CINTERFACE
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <d3d12.h>

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

extern "C" void* uwp_lazy_lookup(const wchar_t* dll, const char* name);

bool g_uwp_pso_times = false; // LocalState/pso_times (uwp_main.cpp), see time_pso

namespace
{
	enum kind : unsigned
	{
		k_res_default, k_res_upload, k_res_readback, k_res_custom,
		k_heap_default, k_heap_upload, k_heap_readback, k_heap_custom,
		k_placed, k_desc_cpu, k_desc_gpu, k_pso, k_root_sig, k_cmd_alloc, k_cmd_list, k_query_heap,
		k_count
	};

	const char* const kind_names[k_count] = {
		"committed default", "committed upload", "committed readback", "committed custom",
		"heap default", "heap upload", "heap readback", "heap custom",
		"placed", "desc heaps cpu", "desc heaps gpu", "PSOs", "root sigs", "cmd allocators", "cmd lists", "query heaps",
	};

	struct counter
	{
		std::atomic<long long> live{0}, bytes{0}, created{0};
	};

	counter g_counters[k_count];

	struct entry
	{
		kind k;
		unsigned long long bytes;
		unsigned long long serial; // tells an object from a later one at the same address
	};

	// Guards g_live and the texts only. Never held while D3D12 works: freeing or making an object can take hundreds of
	// milliseconds, and the RSX thread waited for this lock meanwhile (Earth Defense Force 2025: up to 426 ms frames
	// in which it had worked 31 ms).
	std::mutex g_lock;

	// Calls that took over 5 ms, per kind: made and freed (see uwp_d3d12_slow_calls)
	struct slow_calls
	{
		std::atomic<unsigned> n{0}, max_us{0};
		std::atomic<unsigned long long> us{0};
	};
	slow_calls g_slow_make[k_count + 1], g_slow_free[k_count + 1];

	long long now_us()
	{
		static const long long freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart / freq * 1000000 + t.QuadPart % freq * 1000000 / freq;
	}

	void note_time(slow_calls& s, long long start)
	{
		const long long took = now_us() - start;
		if (took < 5000)
			return;
		s.n++;
		s.us += took;
		for (unsigned old = s.max_us; old < took && !s.max_us.compare_exchange_weak(old, static_cast<unsigned>(took));) {}
	}

	std::unordered_map<void*, entry>* g_live; // never destroyed (objects can outlive static destructors)

	// Release of each object class we have seen, keyed by its vtable.
	struct release_hook
	{
		void* vtbl;
		ULONG(STDMETHODCALLTYPE* orig)(IUnknown*);
	};
	release_hook g_release[32];
	std::atomic<unsigned> g_release_count; // raised after the entry is filled in, read without the lock
	unsigned long long g_serial;

	bool patch(void** slot, void* fn, void** orig)
	{
		DWORD old;
		if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
			return false;
		if (orig)
			*orig = *slot;
		*slot = fn;
		VirtualProtect(slot, sizeof(void*), old, &old);
		return true;
	}

	void forget(std::unordered_map<void*, entry>::iterator it)
	{
		g_counters[it->second.k].live--;
		g_counters[it->second.k].bytes -= it->second.bytes;
		g_live->erase(it);
	}

	ULONG STDMETHODCALLTYPE hooked_release(IUnknown* obj)
	{
		void* vtbl = obj->lpVtbl;
		ULONG(STDMETHODCALLTYPE* orig)(IUnknown*) = nullptr;
		for (unsigned i = 0, n = g_release_count.load(std::memory_order_acquire); i < n; i++)
			if (g_release[i].vtbl == vtbl)
				orig = g_release[i].orig;

		if (!orig)
		{
			// The slot is patched a moment before its entry is published
			std::lock_guard lock(g_lock);
			for (unsigned i = 0, n = g_release_count; i < n; i++)
				if (g_release[i].vtbl == vtbl)
					orig = g_release[i].orig;
		}

		entry was{k_count, 0, 0};
		{
			std::lock_guard lock(g_lock);
			if (auto it = g_live->find(obj); it != g_live->end())
				was = it->second;
		}

		const long long start = now_us();
		const ULONG left = orig(obj);
		note_time(g_slow_free[was.k], start);

		if (!left && was.serial)
		{
			// Another thread may have got a new object at this address by now: only the one that was here goes
			std::lock_guard lock(g_lock);
			if (auto it = g_live->find(obj); it != g_live->end() && it->second.serial == was.serial)
				forget(it);
		}
		return left;
	}

	// The watched device. No reference is held: only used inside its own calls, or while Dozen holds it.
	ID3D12Device* g_dev;

	// The first create call that failed, and whether the device was still there then: a call that fails on a
	// live device can be the cause of a lost one, a call on a lost device is only its victim.
	char g_first_fail[320];
	std::atomic<unsigned> g_fails{0};

	void note_failure(HRESULT hr, kind k, unsigned long long bytes)
	{
		if (g_fails++)
			return;
		const HRESULT removed = g_dev ? g_dev->lpVtbl->GetDeviceRemovedReason(g_dev) : S_OK;
		std::lock_guard lock(g_lock);
		std::snprintf(g_first_fail, sizeof(g_first_fail), "%s of %llu bytes failed (0x%08lx), device %s (0x%08lx), %lld live, %.1f MB of that kind",
			kind_names[k], bytes, static_cast<unsigned long>(hr), FAILED(removed) ? "already lost" : "still fine", static_cast<unsigned long>(removed),
			g_counters[k].live.load(), g_counters[k].bytes.load() / 1048576.0);
	}

	void track(long long start, HRESULT hr, void** out, kind k, unsigned long long bytes)
	{
		note_time(g_slow_make[k], start);
		if (FAILED(hr))
			note_failure(hr, k, bytes);
		if (FAILED(hr) || !out || !*out)
			return;

		auto* obj = static_cast<IUnknown*>(*out);
		std::lock_guard lock(g_lock);
		g_counters[k].created++;
		g_counters[k].live++;
		g_counters[k].bytes += bytes;
		if (auto it = g_live->find(obj); it != g_live->end())
			forget(it); // freed, its thread has not got here yet
		(*g_live)[obj] = {k, bytes, ++g_serial};

		void* vtbl = obj->lpVtbl;
		for (unsigned i = 0; i < g_release_count; i++)
			if (g_release[i].vtbl == vtbl)
				return;
		if (g_release_count < std::size(g_release))
		{
			void* orig = nullptr;
			if (patch(reinterpret_cast<void**>(&obj->lpVtbl->Release), reinterpret_cast<void*>(&hooked_release), &orig))
			{
				g_release[g_release_count] = {vtbl, reinterpret_cast<ULONG(STDMETHODCALLTYPE*)(IUnknown*)>(orig)};
				g_release_count.fetch_add(1, std::memory_order_release);
			}
		}
	}

	kind heap_kind(D3D12_HEAP_TYPE type, kind base)
	{
		switch (type)
		{
		case D3D12_HEAP_TYPE_UPLOAD: return kind(base + 1);
		case D3D12_HEAP_TYPE_READBACK: return kind(base + 2);
		case D3D12_HEAP_TYPE_CUSTOM: return kind(base + 3);
		default: return base;
		}
	}

	ID3D12DeviceVtbl* g_orig; // copy of the original device vtable entries

	unsigned long long resource_bytes(ID3D12Device* dev, const D3D12_RESOURCE_DESC* desc)
	{
		if (!desc)
			return 0;
		if (desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
			return desc->Width;

		const UINT subresources = desc->MipLevels * (desc->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc->DepthOrArraySize);
		UINT64 total = 0;
		g_orig->GetCopyableFootprints(dev, desc, 0, subresources ? subresources : 1, 0, nullptr, nullptr, nullptr, &total);
		return total == ~0ull ? 0 : total * (desc->SampleDesc.Count ? desc->SampleDesc.Count : 1);
	}

	D3D12_RESOURCE_DESC to_desc(const D3D12_RESOURCE_DESC1* d)
	{
		D3D12_RESOURCE_DESC r{};
		if (d)
			r = {d->Dimension, d->Alignment, d->Width, d->Height, d->DepthOrArraySize, d->MipLevels, d->Format, d->SampleDesc, d->Layout, d->Flags};
		return r;
	}

	decltype(ID3D12Device4Vtbl::CreateCommittedResource1) o_ccr1;
	decltype(ID3D12Device8Vtbl::CreateCommittedResource2) o_ccr2;
	decltype(ID3D12Device10Vtbl::CreateCommittedResource3) o_ccr3;
	decltype(ID3D12Device4Vtbl::CreateHeap1) o_heap1;
	decltype(ID3D12Device2Vtbl::CreatePipelineState) o_pso_stream;
	decltype(ID3D12Device4Vtbl::CreateCommandList1) o_cmd_list1;

	HRESULT STDMETHODCALLTYPE h_ccr(ID3D12Device* dev, const D3D12_HEAP_PROPERTIES* props, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
		D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateCommittedResource(dev, props, flags, desc, state, clear, riid, out);
		track(t0, hr, out, heap_kind(props ? props->Type : D3D12_HEAP_TYPE_DEFAULT, k_res_default), resource_bytes(dev, desc));
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_ccr1(ID3D12Device4* dev, const D3D12_HEAP_PROPERTIES* props, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
		D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, ID3D12ProtectedResourceSession* session, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = o_ccr1(dev, props, flags, desc, state, clear, session, riid, out);
		track(t0, hr, out, heap_kind(props ? props->Type : D3D12_HEAP_TYPE_DEFAULT, k_res_default), resource_bytes(reinterpret_cast<ID3D12Device*>(dev), desc));
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_ccr2(ID3D12Device8* dev, const D3D12_HEAP_PROPERTIES* props, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC1* desc,
		D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, ID3D12ProtectedResourceSession* session, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = o_ccr2(dev, props, flags, desc, state, clear, session, riid, out);
		const D3D12_RESOURCE_DESC d = to_desc(desc);
		track(t0, hr, out, heap_kind(props ? props->Type : D3D12_HEAP_TYPE_DEFAULT, k_res_default), resource_bytes(reinterpret_cast<ID3D12Device*>(dev), desc ? &d : nullptr));
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_ccr3(ID3D12Device10* dev, const D3D12_HEAP_PROPERTIES* props, D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC1* desc,
		D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* clear, ID3D12ProtectedResourceSession* session, UINT32 n_formats, DXGI_FORMAT* formats, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = o_ccr3(dev, props, flags, desc, layout, clear, session, n_formats, formats, riid, out);
		const D3D12_RESOURCE_DESC d = to_desc(desc);
		track(t0, hr, out, heap_kind(props ? props->Type : D3D12_HEAP_TYPE_DEFAULT, k_res_default), resource_bytes(reinterpret_cast<ID3D12Device*>(dev), desc ? &d : nullptr));
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_heap(ID3D12Device* dev, const D3D12_HEAP_DESC* desc, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateHeap(dev, desc, riid, out);
		track(t0, hr, out, heap_kind(desc ? desc->Properties.Type : D3D12_HEAP_TYPE_DEFAULT, k_heap_default), desc ? desc->SizeInBytes : 0);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_heap1(ID3D12Device4* dev, const D3D12_HEAP_DESC* desc, ID3D12ProtectedResourceSession* session, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = o_heap1(dev, desc, session, riid, out);
		track(t0, hr, out, heap_kind(desc ? desc->Properties.Type : D3D12_HEAP_TYPE_DEFAULT, k_heap_default), desc ? desc->SizeInBytes : 0);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_placed(ID3D12Device* dev, ID3D12Heap* heap, UINT64 offset, const D3D12_RESOURCE_DESC* desc,
		D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreatePlacedResource(dev, heap, offset, desc, state, clear, riid, out);
		track(t0, hr, out, k_placed, resource_bytes(dev, desc));
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_desc_heap(ID3D12Device* dev, const D3D12_DESCRIPTOR_HEAP_DESC* desc, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateDescriptorHeap(dev, desc, riid, out);
		if (desc)
		{
			const UINT inc = g_orig->GetDescriptorHandleIncrementSize(dev, desc->Type);
			track(t0, hr, out, (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ? k_desc_gpu : k_desc_cpu, 1ull * desc->NumDescriptors * inc);
		}
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_gfx_pso(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateGraphicsPipelineState(dev, desc, riid, out);
		track(t0, hr, out, k_pso, desc ? desc->VS.BytecodeLength + desc->PS.BytecodeLength + desc->GS.BytecodeLength : 0);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_cs_pso(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateComputePipelineState(dev, desc, riid, out);
		track(t0, hr, out, k_pso, desc ? desc->CS.BytecodeLength : 0);
		return hr;
	}

	// The vertex and pixel shader entries found by stream_bytecode
	struct stream_shaders
	{
		D3D12_SHADER_BYTECODE* vs = nullptr;
		D3D12_SHADER_BYTECODE* ps = nullptr;
	};

	// Sums the shader bytecode in a pipeline state stream (the bytes counted for PSOs are DXIL sizes).
	unsigned long long stream_bytecode(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, stream_shaders* found = nullptr)
	{
		if (!desc || !desc->pPipelineStateSubobjectStream)
			return 0;
		unsigned long long total = 0;
		auto* p = static_cast<const char*>(desc->pPipelineStateSubobjectStream);
		const auto* end = p + desc->SizeInBytes;
		while (p + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= end)
		{
			const auto type = *reinterpret_cast<const D3D12_PIPELINE_STATE_SUBOBJECT_TYPE*>(p);
			// Each subobject is its type (padded to pointer alignment) followed by its data, padded to pointer size.
			std::size_t data_size = 0, data_align = sizeof(void*);
			switch (type)
			{
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
				total += reinterpret_cast<const D3D12_SHADER_BYTECODE*>(p + sizeof(void*))->BytecodeLength;
				if (found && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS)
					found->vs = reinterpret_cast<D3D12_SHADER_BYTECODE*>(const_cast<char*>(p) + sizeof(void*));
				if (found && type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS)
					found->ps = reinterpret_cast<D3D12_SHADER_BYTECODE*>(const_cast<char*>(p) + sizeof(void*));
				data_size = sizeof(D3D12_SHADER_BYTECODE);
				break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: data_size = sizeof(void*); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: data_size = sizeof(D3D12_STREAM_OUTPUT_DESC); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: data_size = sizeof(D3D12_BLEND_DESC); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: data_size = sizeof(UINT); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: data_size = sizeof(D3D12_RASTERIZER_DESC); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: data_size = sizeof(D3D12_DEPTH_STENCIL_DESC); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: data_size = sizeof(D3D12_INPUT_LAYOUT_DESC); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: data_size = sizeof(UINT); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: data_size = sizeof(UINT); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: data_size = sizeof(D3D12_RT_FORMAT_ARRAY); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: data_size = sizeof(UINT); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: data_size = sizeof(DXGI_SAMPLE_DESC); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: data_size = sizeof(UINT); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: data_size = sizeof(D3D12_CACHED_PIPELINE_STATE); break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: data_size = sizeof(UINT); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: data_size = sizeof(D3D12_DEPTH_STENCIL_DESC1); data_align = 4; break;
			case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: data_size = sizeof(D3D12_VIEW_INSTANCING_DESC); break;
			default: return total; // unknown layout: stop counting rather than misparse
			}
			const std::size_t offset = (sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) + data_align - 1) & ~(data_align - 1);
			p += (offset + data_size + sizeof(void*) - 1) & ~(sizeof(void*) - 1);
		}
		return total;
	}

	// LocalState/pso_times (test runs only): what one pipeline costs. Each is made three times: as asked, the same again,
	// and without its pixel shader. One line each in g_pso_lines, logged every 10 s (uwp_main.cpp).
	std::mutex g_pso_lines_lock;
	std::string g_pso_lines;

	unsigned long long hash_bytes(const D3D12_SHADER_BYTECODE* code)
	{
		unsigned long long h = 0xcbf29ce484222325ull;
		if (code && code->pShaderBytecode)
			for (SIZE_T i = 0; i < code->BytecodeLength; i++)
				h = (h ^ static_cast<const unsigned char*>(code->pShaderBytecode)[i]) * 0x100000001b3ull;
		return h;
	}

	long long thread_cpu_us()
	{
		FILETIME c, e, k, u;
		if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u))
			return 0;
		return ((static_cast<long long>(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (static_cast<long long>(u.dwHighDateTime) << 32 | u.dwLowDateTime)) / 10;
	}

	void time_pso(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, long long first_us, long long first_cpu)
	{
		stream_shaders sh;
		stream_bytecode(desc, &sh);
		if (!sh.vs || !sh.ps || !sh.ps->BytecodeLength)
			return;

		const auto again = [&](long long& us, long long& cpu)
		{
			void* obj = nullptr;
			const long long c0 = thread_cpu_us(), t0 = now_us();
			const HRESULT hr = o_pso_stream(dev, desc, riid, &obj);
			us = now_us() - t0, cpu = thread_cpu_us() - c0;
			if (SUCCEEDED(hr) && obj)
				static_cast<IUnknown*>(obj)->lpVtbl->Release(static_cast<IUnknown*>(obj));
			return hr;
		};

		long long same_us = 0, same_cpu = 0, vs_us = 0, vs_cpu = 0;
		again(same_us, same_cpu);
		const D3D12_SHADER_BYTECODE ps = *sh.ps;
		const unsigned long long ps_hash = hash_bytes(&ps);
		*sh.ps = {};
		const HRESULT vs_hr = again(vs_us, vs_cpu);
		*sh.ps = ps;

		char line[300];
		std::snprintf(line, sizeof(line), "\nPSO vs %016llx %llu ps %016llx %llu first %lld/%lld same %lld/%lld vsonly %lld/%lld hr %08lx", hash_bytes(sh.vs), static_cast<unsigned long long>(sh.vs->BytecodeLength),
			ps_hash, static_cast<unsigned long long>(ps.BytecodeLength), first_us, first_cpu, same_us, same_cpu, vs_us, vs_cpu, static_cast<unsigned long>(vs_hr));
		std::lock_guard lock(g_pso_lines_lock);
		g_pso_lines += line;
	}

	HRESULT STDMETHODCALLTYPE h_pso_stream(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out)
	{
		if (g_uwp_pso_times && out)
		{
			const long long c0 = thread_cpu_us(), t0 = now_us();
			const HRESULT hr = o_pso_stream(dev, desc, riid, out);
			const long long us = now_us() - t0, cpu = thread_cpu_us() - c0;
			track(t0, hr, out, k_pso, stream_bytecode(desc));
			if (SUCCEEDED(hr))
				time_pso(dev, desc, riid, us, cpu);
			return hr;
		}

		const long long t0 = now_us();
		const HRESULT hr = o_pso_stream(dev, desc, riid, out);
		track(t0, hr, out, k_pso, stream_bytecode(desc));
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_root_sig(ID3D12Device* dev, UINT mask, const void* blob, SIZE_T size, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateRootSignature(dev, mask, blob, size, riid, out);
		track(t0, hr, out, k_root_sig, size);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_cmd_alloc(ID3D12Device* dev, D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateCommandAllocator(dev, type, riid, out);
		track(t0, hr, out, k_cmd_alloc, 0);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_cmd_list(ID3D12Device* dev, UINT mask, D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* alloc, ID3D12PipelineState* pso, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateCommandList(dev, mask, type, alloc, pso, riid, out);
		track(t0, hr, out, k_cmd_list, 0);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_cmd_list1(ID3D12Device4* dev, UINT mask, D3D12_COMMAND_LIST_TYPE type, D3D12_COMMAND_LIST_FLAGS flags, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = o_cmd_list1(dev, mask, type, flags, riid, out);
		track(t0, hr, out, k_cmd_list, 0);
		return hr;
	}

	HRESULT STDMETHODCALLTYPE h_query_heap(ID3D12Device* dev, const D3D12_QUERY_HEAP_DESC* desc, REFIID riid, void** out)
	{
		const long long t0 = now_us();
		const HRESULT hr = g_orig->CreateQueryHeap(dev, desc, riid, out);
		track(t0, hr, out, k_query_heap, desc ? desc->Count * 8ull : 0);
		return hr;
	}

	char g_status[160] = "not installed";
}

// The lines of time_pso since the last call
std::string uwp_d3d12_pso_lines()
{
	std::lock_guard lock(g_pso_lines_lock);
	return std::exchange(g_pso_lines, {});
}

// Called once before the Vulkan device is created (Dozen has loaded d3d12.dll by then).
extern "C" void uwp_d3d12_watch_install()
{
	static bool done = false;
	if (done)
		return;
	done = true;

	using create_fn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
	const auto create = reinterpret_cast<create_fn>(uwp_lazy_lookup(L"d3d12.dll", "D3D12CreateDevice"));
	if (!create)
	{
		std::snprintf(g_status, sizeof(g_status), "d3d12.dll not loaded");
		return;
	}

	ID3D12Device* dev = nullptr;
	const HRESULT hr = create(nullptr, D3D_FEATURE_LEVEL_11_0, IID_ID3D12Device, reinterpret_cast<void**>(&dev));
	if (FAILED(hr) || !dev)
	{
		std::snprintf(g_status, sizeof(g_status), "D3D12CreateDevice failed (0x%08lx)", static_cast<unsigned long>(hr));
		return;
	}

	g_live = new std::unordered_map<void*, entry>();
	g_dev = dev;
	ID3D12DeviceVtbl* vt = dev->lpVtbl;
	g_orig = new ID3D12DeviceVtbl(*vt);

	auto slot = [&](auto& member) { return reinterpret_cast<void**>(&member); };
	auto hook = [&](auto& member, auto fn) { patch(slot(member), reinterpret_cast<void*>(fn), nullptr); };

	hook(vt->CreateCommittedResource, &h_ccr);
	hook(vt->CreateHeap, &h_heap);
	hook(vt->CreatePlacedResource, &h_placed);
	hook(vt->CreateDescriptorHeap, &h_desc_heap);
	hook(vt->CreateGraphicsPipelineState, &h_gfx_pso);
	hook(vt->CreateComputePipelineState, &h_cs_pso);
	hook(vt->CreateRootSignature, &h_root_sig);
	hook(vt->CreateCommandAllocator, &h_cmd_alloc);
	hook(vt->CreateCommandList, &h_cmd_list);
	hook(vt->CreateQueryHeap, &h_query_heap);

	// Later interface versions extend the same vtable; only touch the entries the device implements.
	unsigned version = 0;
	auto supports = [&](REFIID iid) {
		void* p = nullptr;
		if (FAILED(dev->lpVtbl->QueryInterface(dev, iid, &p)) || !p)
			return false;
		const bool same = static_cast<ID3D12Device*>(p)->lpVtbl == vt;
		static_cast<ID3D12Device*>(p)->lpVtbl->Release(static_cast<ID3D12Device*>(p));
		return same;
	};

	if (supports(IID_ID3D12Device2))
	{
		version = 2;
		auto* v2 = reinterpret_cast<ID3D12Device2Vtbl*>(vt);
		o_pso_stream = v2->CreatePipelineState;
		hook(v2->CreatePipelineState, &h_pso_stream);
	}
	if (supports(IID_ID3D12Device4))
	{
		version = 4;
		auto* v4 = reinterpret_cast<ID3D12Device4Vtbl*>(vt);
		o_ccr1 = v4->CreateCommittedResource1;
		o_heap1 = v4->CreateHeap1;
		o_cmd_list1 = v4->CreateCommandList1;
		hook(v4->CreateCommittedResource1, &h_ccr1);
		hook(v4->CreateHeap1, &h_heap1);
		hook(v4->CreateCommandList1, &h_cmd_list1);
	}
	if (supports(IID_ID3D12Device8))
	{
		version = 8;
		auto* v8 = reinterpret_cast<ID3D12Device8Vtbl*>(vt);
		o_ccr2 = v8->CreateCommittedResource2;
		hook(v8->CreateCommittedResource2, &h_ccr2);
	}
	if (supports(IID_ID3D12Device10))
	{
		version = 10;
		auto* v10 = reinterpret_cast<ID3D12Device10Vtbl*>(vt);
		o_ccr3 = v10->CreateCommittedResource3;
		hook(v10->CreateCommittedResource3, &h_ccr3);
	}

	std::snprintf(g_status, sizeof(g_status), "watching device %p (vtable %p, ID3D12Device%u)", static_cast<void*>(dev), static_cast<void*>(vt), version);
	dev->lpVtbl->Release(dev); // the runtime keeps one device per adapter: Dozen holds it too
}

// Call only while Dozen holds the device (straight after one of its calls).
extern "C" bool uwp_d3d12_device_lost()
{
	return g_dev && FAILED(g_dev->lpVtbl->GetDeviceRemovedReason(g_dev));
}

extern "C" void uwp_d3d12_first_failure(char* buf, std::size_t size)
{
	std::lock_guard lock(g_lock);
	std::snprintf(buf, size, "%s (%u failed calls)", g_first_fail[0] ? g_first_fail : "no create call failed", g_fails.load());
}

// "D3D12 live: <kind> N/X MB ..." for the memory log (created counts after the slash in brackets).
extern "C" void uwp_d3d12_watch_summary(char* buf, std::size_t size)
{
	if (!g_live)
	{
		std::snprintf(buf, size, "%s", g_status);
		return;
	}

	std::size_t pos = 0;
	long long total = 0;
	for (unsigned k = 0; k < k_count && pos < size; k++)
	{
		const long long live = g_counters[k].live, bytes = g_counters[k].bytes, created = g_counters[k].created;
		total += (k == k_placed || k == k_pso || k == k_root_sig) ? 0 : bytes;
		if (!created)
			continue;
		pos += std::snprintf(buf + pos, size - pos, "%s%s %lld (%lld made) %.1f MB", pos ? ", " : "", kind_names[k], live, created, bytes / 1048576.0);
	}
	if (pos < size)
		std::snprintf(buf + pos, size - pos, " | memory-owning total %.0f MB", total / 1048576.0);
}

// The D3D12 calls that took over 5 ms since the last call of this, by kind, for the performance log.
extern "C" void uwp_d3d12_slow_calls(char* buf, std::size_t size)
{
	std::size_t pos = 0;
	buf[0] = 0;
	for (unsigned k = 0; k <= k_count; k++)
		for (auto* s : {&g_slow_make[k], &g_slow_free[k]})
			if (const unsigned n = s->n.exchange(0); n && pos < size)
				pos += std::snprintf(buf + pos, size - pos, "%s%s %s %u x %.1f ms, longest %.1f ms", pos ? "; " : "", s == &g_slow_make[k] ? "making" : "freeing",
					k < k_count ? kind_names[k] : "other", n, s->us.exchange(0) / 1000.0 / n, s->max_us.exchange(0) / 1000.0);
}
