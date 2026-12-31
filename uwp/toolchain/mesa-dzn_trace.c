/* D3D12 command list call tracer for debugging Dozen on the Xbox (no D3D12 debug layer there).
 * dzn_trace_macros.h routes every ID3D12GraphicsCommandList*_X() macro call through dzn_trace_note(). */
#include <stdint.h>
#include "util/log.h"

void dzn_trace_note(const void *list, const char *method);
void dzn_trace_dump(const void *list, unsigned last);
static void dzn_trace_dump_copies(const void *list);

/* 4096 was too short: MK Komplete's failing list had more calls than that since its Reset. */
#define DZN_TRACE_RING 65536

struct dzn_trace_entry { const void *list; const char *method; };
static struct dzn_trace_entry dzn_trace_ring[DZN_TRACE_RING];
static uint32_t dzn_trace_pos;

void
dzn_trace_note(const void *list, const char *method)
{
   uint32_t i = __atomic_fetch_add(&dzn_trace_pos, 1, __ATOMIC_RELAXED) % DZN_TRACE_RING;
   dzn_trace_ring[i].list = list;
   dzn_trace_ring[i].method = method;
}

/* Print the last calls made on this command list (since its last Reset), oldest first. */
void
dzn_trace_dump(const void *list, unsigned last)
{
   uint32_t end = __atomic_load_n(&dzn_trace_pos, __ATOMIC_RELAXED);
   uint32_t begin = end > DZN_TRACE_RING ? end - DZN_TRACE_RING : 0;
   uint32_t start = begin;
   for (uint32_t i = end; i-- > begin;) {
      const struct dzn_trace_entry *e = &dzn_trace_ring[i % DZN_TRACE_RING];
      if (e->list == list && e->method && !__builtin_strcmp(e->method, "Reset")) {
         start = i;
         break;
      }
   }
   unsigned count = 0;
   for (uint32_t i = start; i != end; i++)
      count += dzn_trace_ring[i % DZN_TRACE_RING].list == list;
   mesa_loge("dzn: %u D3D12 calls on this command list since its Reset (trace seq %u, showing last %u):", count, start, last);
   unsigned skip = count > last ? count - last : 0, n = 0;
   for (uint32_t i = start; i != end; i++) {
      const struct dzn_trace_entry *e = &dzn_trace_ring[i % DZN_TRACE_RING];
      if (e->list != list || n++ < skip)
         continue;
      mesa_loge("dzn:   #%u %s", n - 1, e->method);
   }
   dzn_trace_dump_copies(list);
}

/* ---- Scratch-list probing ----------------------------------------------------------------
 * Each self-contained call is replayed on its own scratch command list, which is closed right
 * away: if Close() fails, that call alone is invalid on this device. Enabled by DZN_PROBE. */
#define COBJMACROS
#include <stdlib.h>
#include "c11/threads.h"
#include <directx/d3d12.h>
#include "dzn_trace_macros.h"
#include "dzn_abi_helper.h"
#include <stdbool.h>
#include <stdio.h>

void *dzn_probe_list_ = NULL;
void *dzn_probe_begin(void *list);
int dzn_probe_end(const char *method);

static ID3D12CommandAllocator *probe_alloc;
static ID3D12GraphicsCommandList *probe_list;
static mtx_t probe_mtx;
static once_flag probe_once = ONCE_FLAG_INIT;
static int probe_enabled = -1;
static unsigned probe_count, probe_failures, probe_limit = 200000;

static void
probe_init_mtx(void)
{
   mtx_init(&probe_mtx, mtx_plain);
}

void *
dzn_probe_begin(void *list)
{
   if (probe_enabled < 0) {
      /* DZN_PROBE=<n> probes the first n calls, DZN_PROBE=0 all of them (a crash minutes into a game). */
      const char *env = getenv("DZN_PROBE");
      probe_enabled = env != NULL;
      if (env && *env >= '0' && *env <= '9')
         probe_limit = strtoul(env, NULL, 10);
   }
   if (!probe_enabled || probe_failures >= 32 || (probe_limit && probe_count >= probe_limit))
      return NULL;

   call_once(&probe_once, probe_init_mtx);
   mtx_lock(&probe_mtx);
   if (!probe_list) {
      ID3D12GraphicsCommandList *l = list;
      ID3D12Device *dev = NULL;
      if (FAILED(l->lpVtbl->GetDevice(l, &IID_ID3D12Device, (void **)&dev)) ||
          FAILED(dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&probe_alloc)) ||
          FAILED(dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, probe_alloc, NULL, &IID_ID3D12GraphicsCommandList, (void **)&probe_list))) {
         mesa_loge("dzn: probe: could not create scratch command list");
         probe_enabled = 0;
         mtx_unlock(&probe_mtx);
         return NULL;
      }
      dev->lpVtbl->Release(dev);
      mesa_logi("dzn: probe: replaying self-contained D3D12 calls on a scratch list");
   } else {
      probe_alloc->lpVtbl->Reset(probe_alloc);
      probe_list->lpVtbl->Reset(probe_list, probe_alloc, NULL);
   }
   probe_count++;
   return probe_list;
}

int
dzn_probe_end(const char *method)
{
   HRESULT hr = probe_list->lpVtbl->Close(probe_list);
   int failed = FAILED(hr);
   if (failed) {
      probe_failures++;
      mesa_loge("dzn: probe: %s alone breaks a command list (Close 0x%08x, probe #%u)", method, (unsigned)hr, probe_count);
   }
   mtx_unlock(&probe_mtx);
   return failed;
}

#define LOC_FMT "type %d res %p sub %u | fp off %llu fmt %d %ux%ux%u pitch %u"
#define LOC_ARGS(l) (int)(l)->Type, (void *)(l)->pResource, (l)->SubresourceIndex, \
   (unsigned long long)(l)->PlacedFootprint.Offset, (int)(l)->PlacedFootprint.Footprint.Format, \
   (l)->PlacedFootprint.Footprint.Width, (l)->PlacedFootprint.Footprint.Height, \
   (l)->PlacedFootprint.Footprint.Depth, (l)->PlacedFootprint.Footprint.RowPitch

void
dzn_probe_detail_ResourceBarrier(UINT n, const D3D12_RESOURCE_BARRIER *b)
{
   for (UINT i = 0; i < n; i++) {
      if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
         D3D12_RESOURCE_DESC d;
         b[i].Transition.pResource->lpVtbl->GetDesc(b[i].Transition.pResource, &d);
         mesa_loge("dzn:   [%u] transition flags 0x%x res %p (dim %d fmt %d %llux%u flags 0x%x) sub 0x%x: 0x%x -> 0x%x",
                   i, b[i].Flags, (void *)b[i].Transition.pResource, (int)d.Dimension, (int)d.Format,
                   (unsigned long long)d.Width, d.Height, d.Flags, b[i].Transition.Subresource,
                   b[i].Transition.StateBefore, b[i].Transition.StateAfter);
      } else {
         mesa_loge("dzn:   [%u] type %d flags 0x%x", i, (int)b[i].Type, b[i].Flags);
      }
   }
}

void
dzn_probe_detail_CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y, UINT z,
                                   const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
   mesa_loge("dzn:   dst " LOC_FMT " at %u,%u,%u", LOC_ARGS(dst), x, y, z);
   mesa_loge("dzn:   src " LOC_FMT, LOC_ARGS(src));
   if (box)
      mesa_loge("dzn:   box %u,%u,%u - %u,%u,%u", box->left, box->top, box->front, box->right, box->bottom, box->back);
   for (int i = 0; i < 2; i++) {
      const D3D12_TEXTURE_COPY_LOCATION *l = i ? src : dst;
      D3D12_RESOURCE_DESC d;
      l->pResource->lpVtbl->GetDesc(l->pResource, &d);
      mesa_loge("dzn:   %s resource: dim %d fmt %d %llux%ux%u mips %u samples %u layout %d flags 0x%x",
                i ? "src" : "dst", (int)d.Dimension, (int)d.Format, (unsigned long long)d.Width, d.Height,
                d.DepthOrArraySize, d.MipLevels, d.SampleDesc.Count, (int)d.Layout, d.Flags);
   }
}

void
dzn_probe_detail_ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT *c, UINT n, const D3D12_RECT *r)
{
   mesa_loge("dzn:   rtv 0x%llx color %f %f %f %f rects %u%s", (unsigned long long)rtv.ptr, c[0], c[1], c[2], c[3], n, r ? "" : " (null)");
   for (UINT i = 0; r && i < n; i++)
      mesa_loge("dzn:   rect %ld,%ld - %ld,%ld", r[i].left, r[i].top, r[i].right, r[i].bottom);
}

void
dzn_probe_detail_OMSetRenderTargets(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *rtvs, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE *dsv)
{
   mesa_loge("dzn:   %u rtvs (single %d) first 0x%llx dsv %s0x%llx", n, single, rtvs ? (unsigned long long)rtvs[0].ptr : 0ull,
             dsv ? "" : "null ", dsv ? (unsigned long long)dsv->ptr : 0ull);
}

void
dzn_probe_detail_IASetVertexBuffers(UINT start, UINT n, const D3D12_VERTEX_BUFFER_VIEW *v)
{
   for (UINT i = 0; v && i < n; i++)
      mesa_loge("dzn:   vb %u: va 0x%llx size %u stride %u", start + i, (unsigned long long)v[i].BufferLocation, v[i].SizeInBytes, v[i].StrideInBytes);
}

void
dzn_probe_detail_RSSetViewports(UINT n, const D3D12_VIEWPORT *v)
{
   for (UINT i = 0; i < n; i++)
      mesa_loge("dzn:   vp %u: %f,%f %fx%f depth %f-%f", i, v[i].TopLeftX, v[i].TopLeftY, v[i].Width, v[i].Height, v[i].MinDepth, v[i].MaxDepth);
}

void
dzn_probe_detail_RSSetScissorRects(UINT n, const D3D12_RECT *r)
{
   for (UINT i = 0; i < n; i++)
      mesa_loge("dzn:   scissor %u: %ld,%ld - %ld,%ld", i, r[i].left, r[i].top, r[i].right, r[i].bottom);
}

/* ---- Last copies --------------------------------------------------------------------------
 * Always on (no DZN_PROBE needed): the arguments of the last copies are kept, and the ones on a
 * command list that fails to close are printed with their resources, since a copy is usually
 * among its last calls (L.A. Noire, the resolution-scale change). */
#define DZN_COPY_RING 256

struct dzn_trace_copy {
   const void *list;
   int buffer;
   D3D12_TEXTURE_COPY_LOCATION dst, src;
   UINT x, y, z;
   int has_box;
   D3D12_BOX box;
   UINT64 dst_off, src_off, size;
};
static struct dzn_trace_copy dzn_copy_ring[DZN_COPY_RING];
static uint32_t dzn_copy_pos;

/* Checks each copy as it is recorded against what D3D12 accepts, and logs the first invalid ones
 * with their trace sequence number (the dump of a failing list prints the seq of its Reset), so a
 * bad copy is found even when it is thousands of calls before Close. */
static unsigned dzn_copy_invalid;

static unsigned
dzn_trace_planes(DXGI_FORMAT f)
{
   switch (f) {
   case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS:
   case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R32G8X24_TYPELESS:
   case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
   case DXGI_FORMAT_NV12: case DXGI_FORMAT_P010: case DXGI_FORMAT_P016:
      return 2;
   default:
      return 1;
   }
}

/* Size of the location's subresource (texture) or footprint; 0 and a reason when it is invalid. */
static int
dzn_trace_loc_size(const D3D12_TEXTURE_COPY_LOCATION *l, UINT *w, UINT *h, UINT *d, const char **why)
{
   D3D12_RESOURCE_DESC desc;
   l->pResource->lpVtbl->GetDesc(l->pResource, &desc);
   if (l->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
      const D3D12_SUBRESOURCE_FOOTPRINT *f = &l->PlacedFootprint.Footprint;
      *w = f->Width; *h = f->Height; *d = f->Depth;
      if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) { *why = "footprint on a texture"; return 0; }
      if (l->PlacedFootprint.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) { *why = "footprint offset not 512-aligned"; return 0; }
      if (f->RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) { *why = "row pitch not 256-aligned"; return 0; }
      if (!f->Width || !f->Height || !f->Depth) { *why = "empty footprint"; return 0; }
      const int bc = (f->Format >= DXGI_FORMAT_BC1_TYPELESS && f->Format <= DXGI_FORMAT_BC5_SNORM) ||
                     (f->Format >= DXGI_FORMAT_BC6H_TYPELESS && f->Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
      const UINT rows = bc ? (f->Height + 3) / 4 : f->Height;
      /* The last row only needs its used bytes, so count whole pitches up to the row before it. */
      if (l->PlacedFootprint.Offset + (UINT64)f->RowPitch * ((UINT64)rows * f->Depth - 1) > desc.Width) { *why = "footprint past the end of the buffer"; return 0; }
      return 1;
   }
   if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) { *why = "subresource index on a buffer"; return 0; }
   const UINT mips = desc.MipLevels ? desc.MipLevels : 1;
   const UINT layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
   if (l->SubresourceIndex >= mips * layers * dzn_trace_planes(desc.Format)) { *why = "subresource index out of range"; return 0; }
   const UINT mip = l->SubresourceIndex % mips;
   *w = (UINT)(desc.Width >> mip) ? (UINT)(desc.Width >> mip) : 1;
   *h = (desc.Height >> mip) ? (desc.Height >> mip) : 1;
   *d = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? ((desc.DepthOrArraySize >> mip) ? (desc.DepthOrArraySize >> mip) : 1) : 1;
   /* Block-compressed mips are copied in whole 4x4 blocks, even when the mip is smaller. */
   if ((desc.Format >= DXGI_FORMAT_BC1_TYPELESS && desc.Format <= DXGI_FORMAT_BC5_SNORM) ||
       (desc.Format >= DXGI_FORMAT_BC6H_TYPELESS && desc.Format <= DXGI_FORMAT_BC7_UNORM_SRGB)) {
      *w = (*w + 3) & ~3u;
      *h = (*h + 3) & ~3u;
   }
   return 1;
}

static void
dzn_trace_check_copy(const void *list, const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y, UINT z,
                     const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
   UINT sw, sh, sd, dw, dh, dd;
   const char *why = NULL;
   if (!dzn_trace_loc_size(src, &sw, &sh, &sd, &why) || !dzn_trace_loc_size(dst, &dw, &dh, &dd, &why)) {
      /* why is set */
   } else if (box && (box->left >= box->right || box->top >= box->bottom || box->front >= box->back)) {
      why = "empty box";
   } else if (box && (box->right > sw || box->bottom > sh || box->back > sd)) {
      why = "box past the source";
   } else {
      const UINT cw = box ? box->right - box->left : sw, ch = box ? box->bottom - box->top : sh, cd = box ? box->back - box->front : sd;
      if ((UINT64)x + cw > dw || (UINT64)y + ch > dh || (UINT64)z + cd > dd)
         why = "copy past the destination";
   }
   if (!why)
      return;
   if (__atomic_fetch_add(&dzn_copy_invalid, 1, __ATOMIC_RELAXED) >= 64)
      return;
   mesa_loge("dzn: invalid CopyTextureRegion (%s) on list %p at trace seq %u:", why, list,
             __atomic_load_n(&dzn_trace_pos, __ATOMIC_RELAXED) - 1);
   dzn_probe_detail_CopyTextureRegion(dst, x, y, z, src, box);
}

/* Transition barriers name one subresource (or all of them); an index past mips x layers x planes,
 * such as a stencil plane on a color image, breaks the command list the same way a bad copy does. */
void
dzn_trace_check_barriers(const void *list, UINT n, const D3D12_RESOURCE_BARRIER *b)
{
   for (UINT i = 0; i < n; i++) {
      if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ||
          b[i].Transition.Subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
         continue;
      D3D12_RESOURCE_DESC d;
      b[i].Transition.pResource->lpVtbl->GetDesc(b[i].Transition.pResource, &d);
      const UINT count = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? 1 :
         (d.MipLevels ? d.MipLevels : 1) * (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : d.DepthOrArraySize) *
         dzn_trace_planes(d.Format);
      if (b[i].Transition.Subresource < count ||
          __atomic_fetch_add(&dzn_copy_invalid, 1, __ATOMIC_RELAXED) >= 64)
         continue;
      mesa_loge("dzn: invalid ResourceBarrier [%u] (subresource %u of %u) on list %p at trace seq %u:", i,
                b[i].Transition.Subresource, count, list, __atomic_load_n(&dzn_trace_pos, __ATOMIC_RELAXED) - 1);
      dzn_probe_detail_ResourceBarrier(1, &b[i]);
   }
}

void
dzn_trace_copy_tex(const void *list, const D3D12_TEXTURE_COPY_LOCATION *dst, UINT x, UINT y, UINT z,
                   const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box)
{
   dzn_trace_check_copy(list, dst, x, y, z, src, box);
   struct dzn_trace_copy *c = &dzn_copy_ring[__atomic_fetch_add(&dzn_copy_pos, 1, __ATOMIC_RELAXED) % DZN_COPY_RING];
   c->list = NULL;
   c->buffer = 0;
   c->dst = *dst;
   c->src = *src;
   c->x = x; c->y = y; c->z = z;
   c->has_box = box != NULL;
   if (box)
      c->box = *box;
   __atomic_store_n(&c->list, list, __ATOMIC_RELEASE);
}

void
dzn_trace_copy_buf(const void *list, ID3D12Resource *dst, UINT64 dst_off, ID3D12Resource *src, UINT64 src_off, UINT64 size)
{
   D3D12_RESOURCE_DESC dd, sd;
   dst->lpVtbl->GetDesc(dst, &dd);
   src->lpVtbl->GetDesc(src, &sd);
   if ((dst_off + size > dd.Width || src_off + size > sd.Width || !size) &&
       __atomic_fetch_add(&dzn_copy_invalid, 1, __ATOMIC_RELAXED) < 64)
      mesa_loge("dzn: invalid CopyBufferRegion on list %p at trace seq %u: %llu bytes, dst %p+%llu of %llu, src %p+%llu of %llu",
                list, __atomic_load_n(&dzn_trace_pos, __ATOMIC_RELAXED) - 1, (unsigned long long)size,
                (void *)dst, (unsigned long long)dst_off, (unsigned long long)dd.Width,
                (void *)src, (unsigned long long)src_off, (unsigned long long)sd.Width);
   struct dzn_trace_copy *c = &dzn_copy_ring[__atomic_fetch_add(&dzn_copy_pos, 1, __ATOMIC_RELAXED) % DZN_COPY_RING];
   c->list = NULL;
   c->buffer = 1;
   c->dst.pResource = dst;
   c->src.pResource = src;
   c->dst_off = dst_off; c->src_off = src_off; c->size = size;
   __atomic_store_n(&c->list, list, __ATOMIC_RELEASE);
}

static void
dzn_trace_dump_copies(const void *list)
{
   uint32_t end = __atomic_load_n(&dzn_copy_pos, __ATOMIC_RELAXED);
   uint32_t begin = end > DZN_COPY_RING ? end - DZN_COPY_RING : 0;
   unsigned shown = 0;
   for (uint32_t i = end; i-- > begin && shown < 32;) {
      const struct dzn_trace_copy *c = &dzn_copy_ring[i % DZN_COPY_RING];
      if (__atomic_load_n(&c->list, __ATOMIC_ACQUIRE) != list)
         continue;
      shown++;
      if (c->buffer) {
         D3D12_RESOURCE_DESC dd, sd;
         c->dst.pResource->lpVtbl->GetDesc(c->dst.pResource, &dd);
         c->src.pResource->lpVtbl->GetDesc(c->src.pResource, &sd);
         mesa_loge("dzn: copy (newest first) %u: buffer %llu bytes, dst %p+%llu of %llu, src %p+%llu of %llu", shown,
                   (unsigned long long)c->size, (void *)c->dst.pResource, (unsigned long long)c->dst_off, (unsigned long long)dd.Width,
                   (void *)c->src.pResource, (unsigned long long)c->src_off, (unsigned long long)sd.Width);
      } else {
         mesa_loge("dzn: copy (newest first) %u: texture", shown);
         dzn_probe_detail_CopyTextureRegion(&c->dst, c->x, c->y, c->z, &c->src, c->has_box ? &c->box : NULL);
      }
   }
   if (!shown)
      mesa_loge("dzn: no copies recorded on this command list among the last %u copies", DZN_COPY_RING);
}

/* Game Vault: the runtime removes the device (0x887a0001, invalid call) when a view or a submission is invalid, and
 * says nothing without the debug layer, which the Xbox lacks. Players' logs only showed the calls that failed afterwards
 * ("out of memory" from CreateDescriptorHeap). Called straight after each of them: writes the first one down, once. */
bool dzn_lost_check(struct ID3D12Device *dev, const char *what, struct ID3D12Resource *res, const void *desc, unsigned desc_size);
bool
dzn_lost_check(struct ID3D12Device *dev, const char *what, struct ID3D12Resource *res, const void *desc, unsigned desc_size)
{
   static bool done;
   if (done)
      return false;
   HRESULT hr = ID3D12Device_GetDeviceRemovedReason(dev);
   if (SUCCEEDED(hr))
      return false;
   done = true;

   char hex[600] = "";
   for (unsigned i = 0, n = 0; desc && i + 4 <= desc_size && n < sizeof(hex) - 12; i += 4)
      n += snprintf(hex + n, sizeof(hex) - n, " %08x", *(const uint32_t *)((const char *)desc + i));

   if (res) {
      D3D12_RESOURCE_DESC r = dzn_ID3D12Resource_GetDesc(res);
      mesa_loge("dzn: the device was removed (0x%08x) by %s: desc%s | resource dim %d %llux%u x%u mips %u fmt %d samples %u flags 0x%x",
                (unsigned)hr, what, hex, (int)r.Dimension, (unsigned long long)r.Width, (unsigned)r.Height,
                (unsigned)r.DepthOrArraySize, (unsigned)r.MipLevels, (int)r.Format, (unsigned)r.SampleDesc.Count, (unsigned)r.Flags);
   } else {
      mesa_loge("dzn: the device was removed (0x%08x) by %s: desc%s", (unsigned)hr, what, hex);
   }
   return true;
}

/* ---- View checks -------------------------------------------------------------------------
 * There is no debug layer on the Xbox, and an invalid view ends the game (device removed, 0x887a0001). What is
 * certainly wrong (outside the resource, or a use the resource was not made for) becomes a null view, which draws
 * black at worst. What the runtime really removes the device for was measured with 145 invalid calls on a PC (12-31):
 * views and samplers at once, submitting a list that is open or whose Close failed; never the commands inside a list. */
#include <string.h>
#include "util/simple_mtx.h"

static unsigned
view_family(DXGI_FORMAT f)
{
   static const struct { uint8_t first, last; } fam[] = {
      {1, 4}, {5, 8}, {9, 14}, {15, 18}, {19, 22}, {23, 25}, {26, 26}, {27, 32}, {33, 38}, {39, 43}, {44, 47}, {48, 52},
      {53, 59}, {60, 65}, {70, 72}, {73, 75}, {76, 78}, {79, 81}, {82, 84}, {94, 96}, {97, 99},
   };
   if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_TYPELESS || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return 200;
   if (f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_TYPELESS || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) return 201;
   for (unsigned i = 0; i < sizeof(fam) / sizeof(fam[0]); i++)
      if ((unsigned)f >= fam[i].first && (unsigned)f <= fam[i].last)
         return 100 + i;
   return 1000 + (unsigned)f;
}

static bool
view_typeless(DXGI_FORMAT f)
{
   switch ((int)f) {
   case 1: case 5: case 9: case 15: case 19: case 23: case 27: case 33: case 39: case 44: case 48: case 53: case 60:
   case 70: case 73: case 76: case 79: case 82: case 90: case 92: case 94: case 97: return true;
   default: return false;
   }
}

static bool
view_depth_format(DXGI_FORMAT f)
{
   return f == DXGI_FORMAT_D16_UNORM || f == DXGI_FORMAT_D24_UNORM_S8_UINT || f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
}

static int view_block = -1;

/* True: make it a null view. why == NULL: fine. */
static bool
view_report(const char *kind, const char *why, bool certain, const D3D12_RESOURCE_DESC *r, const void *desc, unsigned size)
{
   if (!why)
      return false;
   if (view_block < 0)
      view_block = getenv("DZN_VIEW_PASS") ? 0 : 1;

   /* One line per kind, reason and format, and how often it came */
   static struct { const char *kind, *why; unsigned fmt, count; } seen[64];
   static simple_mtx_t lock = SIMPLE_MTX_INITIALIZER;
   const unsigned fmt = r ? (unsigned)r->Format | ((const uint32_t *)desc)[0] << 16 : 0;
   bool show = false;
   unsigned n = 0;
   simple_mtx_lock(&lock);
   for (unsigned i = 0; i < 64; i++) {
      if (!seen[i].kind)
         seen[i].kind = kind, seen[i].why = why, seen[i].fmt = fmt;
      if (seen[i].kind == kind && seen[i].why == why && seen[i].fmt == fmt) {
         n = ++seen[i].count;
         show = (n & (n - 1)) == 0;
         break;
      }
   }
   simple_mtx_unlock(&lock);

   if (show) {
      char hex[256] = "";
      for (unsigned i = 0, k = 0; i + 4 <= size && k < sizeof(hex) - 12; i += 4)
         k += snprintf(hex + k, sizeof(hex) - k, " %x", *(const uint32_t *)((const char *)desc + i));
      mesa_loge("dzn: bad view: %s: %s (x%u, %s): desc%s | resource dim %d %llux%u x%u mips %u fmt %d samples %u flags 0x%x",
                kind, why, n, certain && view_block ? "made harmless" : "passed on", hex,
                r ? (int)r->Dimension : -1, r ? (unsigned long long)r->Width : 0, r ? (unsigned)r->Height : 0,
                r ? (unsigned)r->DepthOrArraySize : 0, r ? (unsigned)r->MipLevels : 0, r ? (int)r->Format : 0,
                r ? (unsigned)r->SampleDesc.Count : 0, r ? (unsigned)r->Flags : 0);
   }
   return certain && view_block;
}

static const char *
view_buffer_why(const D3D12_RESOURCE_DESC *r, uint64_t first, uint64_t num, uint64_t stride, bool raw)
{
   if (r->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
      return "buffer view of a texture";
   if (!num)
      return "no elements";
   if ((first + num) * stride > r->Width)
      return "past the end of the buffer";
   if (raw && (first & 3))
      return "raw view not on 16 bytes";
   return NULL;
}

static unsigned
view_texel_size(DXGI_FORMAT f, unsigned stride)
{
   if (stride)
      return stride;
   const unsigned i = (unsigned)f;
   return i <= 4 ? 16 : i <= 8 ? 12 : i <= 22 ? 8 : i <= 47 ? 4 : i <= 59 ? 2 : i <= 66 ? 1 : i == 67 || i == 68 || i == 69 ? 4 :
          i == 85 || i == 86 || i == 115 || i == 191 ? 2 : i >= 87 && i <= 93 ? 4 : 1;
}

static const char *
view_range_why(const D3D12_RESOURCE_DESC *r, unsigned mip, unsigned mips, unsigned layer, unsigned layers)
{
   if (r->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
      return "texture view of a buffer";
   if (!mips || !layers)
      return "no mips or layers";
   if (mip >= r->MipLevels || (mips != ~0u && mip + mips > r->MipLevels))
      return "past the last mip";
   if (r->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D && layers != ~0u && layer + layers > r->DepthOrArraySize)
      return "past the last layer";
   return NULL;
}

/* Certain: the runtime removes the device for these. Casts inside one family depend on the driver, so those are only logged. */
static bool
view_format_fatal(const D3D12_RESOURCE_DESC *r, DXGI_FORMAT f)
{
   return f == DXGI_FORMAT_UNKNOWN ? view_typeless(r->Format) : view_typeless(f) || view_family(f) != view_family(r->Format);
}

static const char *
view_format_why(const D3D12_RESOURCE_DESC *r, DXGI_FORMAT f)
{
   if (f == DXGI_FORMAT_UNKNOWN)
      return view_typeless(r->Format) ? "no format for a typeless resource" : NULL;
   if (view_typeless(f))
      return "typeless format";
   if (view_family(f) != view_family(r->Format))
      return "format of another family";
   if (!view_typeless(r->Format) && f != r->Format)
      return "other format than the typed resource";
   return NULL;
}

void
dzn_checked_srv(ID3D12Device *dev, ID3D12Resource *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
   if (res && desc) {
      const D3D12_RESOURCE_DESC r = dzn_ID3D12Resource_GetDesc(res);
      const char *why = NULL, *fmt = NULL;
      const bool ms = r.SampleDesc.Count > 1;
      switch (desc->ViewDimension) {
      case D3D12_SRV_DIMENSION_BUFFER:
         why = view_buffer_why(&r, desc->Buffer.FirstElement, desc->Buffer.NumElements,
                               view_texel_size(desc->Format, desc->Buffer.StructureByteStride), desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW);
         break;
      case D3D12_SRV_DIMENSION_TEXTURE1D: why = view_range_why(&r, desc->Texture1D.MostDetailedMip, desc->Texture1D.MipLevels, 0, 1); break;
      case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: why = view_range_why(&r, desc->Texture1DArray.MostDetailedMip, desc->Texture1DArray.MipLevels, desc->Texture1DArray.FirstArraySlice, desc->Texture1DArray.ArraySize); break;
      case D3D12_SRV_DIMENSION_TEXTURE2D: why = view_range_why(&r, desc->Texture2D.MostDetailedMip, desc->Texture2D.MipLevels, 0, 1); break;
      case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: why = view_range_why(&r, desc->Texture2DArray.MostDetailedMip, desc->Texture2DArray.MipLevels, desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize); break;
      case D3D12_SRV_DIMENSION_TEXTURE2DMS: why = view_range_why(&r, 0, 1, 0, 1); break;
      case D3D12_SRV_DIMENSION_TEXTURE3D: why = view_range_why(&r, desc->Texture3D.MostDetailedMip, desc->Texture3D.MipLevels, 0, 1); break;
      case D3D12_SRV_DIMENSION_TEXTURECUBE: why = view_range_why(&r, desc->TextureCube.MostDetailedMip, desc->TextureCube.MipLevels, 0, 6); break;
      case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: why = view_range_why(&r, desc->TextureCubeArray.MostDetailedMip, desc->TextureCubeArray.MipLevels, desc->TextureCubeArray.First2DArrayFace, desc->TextureCubeArray.NumCubes * 6); break;
      default: break;
      }
      if (!why && desc->ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
         const bool want_ms = desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMS || desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
         const D3D12_RESOURCE_DIMENSION dim =
            desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D :
            desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1D || desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
         if (want_ms != ms)
            why = "sample count and view kind differ";
         else if (r.Dimension != dim)
            why = "view of another dimension";
         else if (r.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
            why = "resource not made for reading";
         else if (view_depth_format(desc->Format))
            why = "depth format for reading";
         else if (desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
                  (desc->Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || desc->Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) != (desc->Texture2D.PlaneSlice == 1))
            why = "stencil plane and format differ";
         else
            fmt = view_format_why(&r, desc->Format);
      }
      if (view_report("SRV", why, true, &r, desc, sizeof(*desc)))
         res = NULL;
      else
         if (view_report("SRV", fmt, fmt && view_format_fatal(&r, desc->Format), &r, desc, sizeof(*desc)))
            res = NULL;
   }
   D3D12_SHADER_RESOURCE_VIEW_DESC null_desc;
   if (!res && desc) { /* the description of a null view has to be valid as well */
      null_desc = *desc;
      if (null_desc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
         null_desc.Buffer.FirstElement = 0;
         null_desc.Buffer.NumElements = 4;
         if (null_desc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)
            null_desc.Format = DXGI_FORMAT_R32_TYPELESS;
         else if (!null_desc.Buffer.StructureByteStride && (view_typeless(null_desc.Format) || null_desc.Format == DXGI_FORMAT_UNKNOWN))
            null_desc.Format = DXGI_FORMAT_R32_UINT;
      } else {
         if (view_typeless(null_desc.Format) || null_desc.Format == DXGI_FORMAT_UNKNOWN || view_depth_format(null_desc.Format))
            null_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
         if (null_desc.ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D && null_desc.Texture2D.PlaneSlice)
            null_desc.Format = DXGI_FORMAT_R8G8B8A8_UINT, null_desc.Texture2D.PlaneSlice = 0;
      }
      desc = &null_desc;
   }
   dev->lpVtbl->CreateShaderResourceView(dev, res, desc, h);
}

void
dzn_checked_uav(ID3D12Device *dev, ID3D12Resource *res, ID3D12Resource *counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
   if (res && desc) {
      const D3D12_RESOURCE_DESC r = dzn_ID3D12Resource_GetDesc(res);
      const char *why = NULL, *fmt = NULL;
      switch (desc->ViewDimension) {
      case D3D12_UAV_DIMENSION_BUFFER:
         why = view_buffer_why(&r, desc->Buffer.FirstElement, desc->Buffer.NumElements,
                               view_texel_size(desc->Format, desc->Buffer.StructureByteStride), desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW);
         break;
      case D3D12_UAV_DIMENSION_TEXTURE2D: why = view_range_why(&r, desc->Texture2D.MipSlice, 1, 0, 1); break;
      case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: why = view_range_why(&r, desc->Texture2DArray.MipSlice, 1, desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize); break;
      case D3D12_UAV_DIMENSION_TEXTURE3D: why = view_range_why(&r, desc->Texture3D.MipSlice, 1, 0, 1); break;
      default: break;
      }
      if (!why && !(r.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
         why = "resource not made for writing";
      if (!why && desc->ViewDimension != D3D12_UAV_DIMENSION_BUFFER)
         fmt = view_format_why(&r, desc->Format);
      if (view_report("UAV", why, true, &r, desc, sizeof(*desc)))
         res = NULL, counter = NULL;
      else
         if (view_report("UAV", fmt, fmt && view_format_fatal(&r, desc->Format), &r, desc, sizeof(*desc)))
            res = NULL, counter = NULL;
   }
   dev->lpVtbl->CreateUnorderedAccessView(dev, res, counter, desc, h);
}

void
dzn_checked_cbv(ID3D12Device *dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
   D3D12_CONSTANT_BUFFER_VIEW_DESC d = *desc;
   const char *why = (d.BufferLocation & 255) ? "address not on 256 bytes" : (d.SizeInBytes & 255) ? "size not a multiple of 256" :
                     d.SizeInBytes > 65536 ? "larger than 64 KB" : d.BufferLocation && !d.SizeInBytes ? "no size" : NULL;
   if (view_report("CBV", why, true, NULL, desc, sizeof(*desc)))
      d.BufferLocation = 0, d.SizeInBytes = 0;
   dev->lpVtbl->CreateConstantBufferView(dev, &d, h);
}

void
dzn_checked_rtv(ID3D12Device *dev, ID3D12Resource *res, const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
   if (res && desc) {
      const D3D12_RESOURCE_DESC r = dzn_ID3D12Resource_GetDesc(res);
      const char *why = NULL;
      switch (desc->ViewDimension) {
      case D3D12_RTV_DIMENSION_TEXTURE2D: why = view_range_why(&r, desc->Texture2D.MipSlice, 1, 0, 1); break;
      case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: why = view_range_why(&r, desc->Texture2DArray.MipSlice, 1, desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize); break;
      case D3D12_RTV_DIMENSION_TEXTURE3D: why = view_range_why(&r, desc->Texture3D.MipSlice, 1, 0, 1); break;
      default: break;
      }
      if (!why && !(r.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
         why = "resource not made as a render target";
      if (view_report("RTV", why, true, &r, desc, sizeof(*desc)))
         res = NULL;
      else
         if (view_report("RTV", view_format_why(&r, desc->Format), view_format_fatal(&r, desc->Format), &r, desc, sizeof(*desc)))
            res = NULL;
   }
   dev->lpVtbl->CreateRenderTargetView(dev, res, desc, h);
}

void
dzn_checked_dsv(ID3D12Device *dev, ID3D12Resource *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
   if (res && desc) {
      const D3D12_RESOURCE_DESC r = dzn_ID3D12Resource_GetDesc(res);
      const char *why = NULL;
      switch (desc->ViewDimension) {
      case D3D12_DSV_DIMENSION_TEXTURE2D: why = view_range_why(&r, desc->Texture2D.MipSlice, 1, 0, 1); break;
      case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: why = view_range_why(&r, desc->Texture2DArray.MipSlice, 1, desc->Texture2DArray.FirstArraySlice, desc->Texture2DArray.ArraySize); break;
      default: break;
      }
      if (!why && !(r.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
         why = "resource not made for depth";
      if (!why && desc->Format != DXGI_FORMAT_UNKNOWN && !view_depth_format(desc->Format))
         why = "not a depth format";
      if (view_report("DSV", why, true, &r, desc, sizeof(*desc)))
         res = NULL;
      else
         if (view_report("DSV", view_format_why(&r, desc->Format), view_format_fatal(&r, desc->Format), &r, desc, sizeof(*desc)))
            res = NULL;
   }
   D3D12_DEPTH_STENCIL_VIEW_DESC null_desc;
   if (!res && desc && !view_depth_format(desc->Format)) {
      null_desc = *desc;
      null_desc.Format = DXGI_FORMAT_D32_FLOAT;
      desc = &null_desc;
   }
   dev->lpVtbl->CreateDepthStencilView(dev, res, desc, h);
}

/* LOD bias outside -16..15.99 (RSX goes up to 15.996), anisotropy over 16 and NaN all remove the device. */
void
dzn_checked_sampler(ID3D12Device *dev, const D3D12_SAMPLER_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
   D3D12_SAMPLER_DESC s = *desc;
   const char *why = !(s.MipLODBias >= D3D12_MIP_LOD_BIAS_MIN && s.MipLODBias <= D3D12_MIP_LOD_BIAS_MAX) ? "LOD bias out of range" :
                     s.MaxAnisotropy > D3D12_REQ_MAXANISOTROPY ? "anisotropy over 16" :
                     !(s.MinLOD == s.MinLOD) || !(s.MaxLOD == s.MaxLOD) ? "LOD is not a number" :
                     (unsigned)s.AddressU - 1 > 4 || (unsigned)s.AddressV - 1 > 4 || (unsigned)s.AddressW - 1 > 4 ? "address mode" : NULL;
   if (view_report("sampler", why, true, NULL, desc, sizeof(*desc))) {
      s.MipLODBias = s.MipLODBias > D3D12_MIP_LOD_BIAS_MAX ? D3D12_MIP_LOD_BIAS_MAX : s.MipLODBias >= D3D12_MIP_LOD_BIAS_MIN ? s.MipLODBias :
                     s.MipLODBias < D3D12_MIP_LOD_BIAS_MIN ? D3D12_MIP_LOD_BIAS_MIN : 0.0f;
      if (s.MaxAnisotropy > D3D12_REQ_MAXANISOTROPY) s.MaxAnisotropy = D3D12_REQ_MAXANISOTROPY;
      if (!(s.MinLOD == s.MinLOD)) s.MinLOD = 0.0f;
      if (!(s.MaxLOD == s.MaxLOD)) s.MaxLOD = D3D12_FLOAT32_MAX;
      if ((unsigned)s.AddressU - 1 > 4) s.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      if ((unsigned)s.AddressV - 1 > 4) s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      if ((unsigned)s.AddressW - 1 > 4) s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
   }
   dev->lpVtbl->CreateSampler(dev, &s, h);
}
