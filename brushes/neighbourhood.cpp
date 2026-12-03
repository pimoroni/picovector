#include <algorithm>
#include <climits>
#include <cstring>

#include "../brush.hpp"
#include "../picovector_working_buffer.h"

namespace picovector {

  // Blending for brushes that read around the pixel they write (nb_radius() > 0:
  // blur, oilpaint). Every result is computed from original pixels only, so the
  // output is the same on one core or two, and the same for an RGBA target and
  // a 565 one up to the final pack:
  //  - a batch is walked a row at a time and each finished row is held in a
  //    ring of radius + 1 rows, written back once no later row reads under it.
  //  - on two cores the rows split into a top half (core0, downwards) and a
  //    bottom half (core1, upwards). Each ring ends up holding the rows next to
  //    the seam, which the other core reads, so those are written after the join.
  //  - a draw rasterised in tiles holds back each tile's right and bottom
  //    `radius` columns/rows (what a later tile reads) in strips, written when
  //    the draw ends.
  // It all lives in the brush region at the end of the working buffer, in the
  // target's own pixel format. A batch that doesn't fit is blended in place in
  // one pass (deterministic, but it reads rows it has already written). So is a
  // batch the span buffer split part-way through a tile.

  #define NB_CHUNK 64

  static uint8_t *nb_region() {
    return (uint8_t *)PicoVector_working_buffer + PV_WORKING_BUFFER_SIZE - PV_BRUSH_REGION_SIZE;
  }

  static inline uint16_t nb_pack(uint32_t c, uint16_t *) { return pv_8888_to_565(c); }
  static inline uint32_t nb_pack(uint32_t c, uint32_t *) { return c; }

  // ---- tiled draws -----------------------------------------------------------
  // Strips at the start of the region: one per vertical tile edge (radius
  // columns x area height), then one per horizontal edge (radius rows x area
  // width). A pixel in both goes to the horizontal strip.

  static struct {
    bool active;
    int r, bpp;
    int ax, ay, aw, ah;
    int tw, th, ntx, nty;
    size_t bytes;
    int vx, hy;                 // the current tile's first held column and row
    uint8_t *vstrip, *hstrip;   // where they go
  } nb_draw = { false, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, INT_MAX, INT_MAX, nullptr, nullptr };

  static uint8_t *nb_vstrip(int tx) { return nb_region() + (size_t)tx * nb_draw.r * nb_draw.ah * nb_draw.bpp; }
  static uint8_t *nb_hstrip(int ty) {
    return nb_vstrip(nb_draw.ntx - 1) + (size_t)ty * nb_draw.r * nb_draw.aw * nb_draw.bpp;
  }

  // copy a w x h block between the target and a strip with row stride `stride`
  static void nb_copy(image_t *target, uint8_t *strip, int x, int y, int w, int h, int stride, bool out) {
    int bpp = nb_draw.bpp;
    for(int row = 0; row < h; row++) {
      uint8_t *t = (uint8_t *)target->ptr(x, y + row);
      uint8_t *s = strip + (size_t)row * stride * bpp;
      if(out) memcpy(t, s, (size_t)w * bpp);
      else    memcpy(s, t, (size_t)w * bpp);
    }
  }

  static void nb_strips(image_t *target, bool out) {
    int r = nb_draw.r;
    for(int tx = 0; tx < nb_draw.ntx - 1; tx++)
      nb_copy(target, nb_vstrip(tx), nb_draw.ax + (tx + 1) * nb_draw.tw - r, nb_draw.ay, r, nb_draw.ah, r, out);
    for(int ty = 0; ty < nb_draw.nty - 1; ty++)
      nb_copy(target, nb_hstrip(ty), nb_draw.ax, nb_draw.ay + (ty + 1) * nb_draw.th - r, nb_draw.aw, r, nb_draw.aw, out);
  }

  void pv_nb_draw_begin(image_t *target, brush_t *brush, rect_t area, int tile_w, int tile_h) {
    nb_draw.active = false;
    int r = brush->nb_radius();
    if(r <= 0 || target->has_palette()) return;
    int aw = (int)area.w, ah = (int)area.h;
    int ntx = (aw + tile_w - 1) / tile_w, nty = (ah + tile_h - 1) / tile_h;
    if(ntx * nty < 2 || r > tile_w || r > tile_h) return;
    int bpp = target->pixel_format() == RGB565 ? 2 : 4;
    size_t bytes = ((size_t)(ntx - 1) * r * ah + (size_t)(nty - 1) * r * aw) * bpp;
    bytes = (bytes + 3) & ~(size_t)3;
    size_t ring = (size_t)(r + 1) * (aw < tile_w ? aw : tile_w) * bpp;
    if(bytes + ring > PV_BRUSH_REGION_SIZE) return;
    nb_draw = { true, r, bpp, (int)area.x, (int)area.y, aw, ah, tile_w, tile_h, ntx, nty, bytes,
                INT_MAX, INT_MAX, nullptr, nullptr };
    nb_strips(target, false);
  }

  void pv_nb_draw_tile(rect_t tile) {
    if(!nb_draw.active) return;
    int tx = ((int)tile.x - nb_draw.ax) / nb_draw.tw, ty = ((int)tile.y - nb_draw.ay) / nb_draw.th;
    bool right = tx < nb_draw.ntx - 1, below = ty < nb_draw.nty - 1;
    nb_draw.vx = right ? (int)(tile.x + tile.w) - nb_draw.r : INT_MAX;
    nb_draw.hy = below ? (int)(tile.y + tile.h) - nb_draw.r : INT_MAX;
    nb_draw.vstrip = right ? nb_vstrip(tx) : nullptr;
    nb_draw.hstrip = below ? nb_hstrip(ty) : nullptr;
  }

  void pv_nb_draw_end(image_t *target) {
    if(!nb_draw.active) return;
    if(target->pixel_format() == RGB565) pv_fence_565();
    nb_strips(target, true);
    nb_draw.active = false;
    nb_draw.vx = nb_draw.hy = INT_MAX;
  }

  // write a finished run to the target, or to a strip if a later tile reads it
  template <typename RAW>
  static void nb_store(image_t *target, int x, int y, int w, const uint8_t *mask, const RAW *src) {
    RAW *dst;
    int split = w;
    if(y >= nb_draw.hy) {
      dst = (RAW *)nb_draw.hstrip + (size_t)(y - nb_draw.hy) * nb_draw.aw + (x - nb_draw.ax);
    } else {
      dst = (RAW *)target->ptr(x, y);
      if(x + w > nb_draw.vx) split = x < nb_draw.vx ? nb_draw.vx - x : 0;
    }
    for(int k = 0; k < split; k++) if(!mask || mask[k]) dst[k] = src[k];
    if(split == w) return;
    dst = (RAW *)nb_draw.vstrip + (size_t)(y - nb_draw.ay) * nb_draw.r + (x + split - nb_draw.vx);
    for(int k = split; k < w; k++) if(!mask || mask[k]) dst[k - split] = src[k];
  }

  // ---- spans -----------------------------------------------------------------

  struct nb_span_t { int x, y, w; const uint8_t *mask; };

  static inline nb_span_t nb_span(bool masked, int i) {
    if(masked) { const pv_masked_span &s = _masked_spans()[i]; return { s.x, s.y, s.w, s.mask }; }
    const pv_span &s = _spans()[i];
    return { s.x, s.y, s.w, nullptr };
  }

  // compute one run into `dst`, NB_CHUNK pixels at a time
  template <typename RAW>
  static void nb_compute(image_t *target, brush_t *brush, const nb_span_t &s, RAW *dst) {
    uint32_t tmp[NB_CHUNK];
    for(int off = 0; off < s.w; off += NB_CHUNK) {
      int n = s.w - off < NB_CHUNK ? s.w - off : NB_CHUNK;
      const uint8_t *mask = s.mask ? s.mask + off : nullptr;
      if(mask) {
        int k = 0;
        while(k < n && !mask[k]) k++;
        if(k == n) continue;
      }
      brush->nb_row(target, s.x + off, s.y, n, mask, tmp);
      for(int k = 0; k < n; k++) dst[off + k] = nb_pack(tmp[k], dst);
    }
  }

  template <typename RAW>
  static void nb_in_place(image_t *target, brush_t *brush, int i0, int i1, int step, bool masked) {
    RAW tmp[NB_CHUNK];
    for(int i = i0; i < i1; i += step) {
      nb_span_t s = nb_span(masked, i);
      for(int off = 0; off < s.w; off += NB_CHUNK) {
        nb_span_t c = { s.x + off, s.y, s.w - off < NB_CHUNK ? s.w - off : NB_CHUNK, s.mask ? s.mask + off : nullptr };
        nb_compute<RAW>(target, brush, c, tmp);
        nb_store<RAW>(target, c.x, c.y, c.w, c.mask, tmp);
      }
    }
  }

  void pv_nb_in_place(image_t *target, brush_t *brush, int i0, int i1, int step, bool masked) {
    if(target->pixel_format() == RGB565) nb_in_place<uint16_t>(target, brush, i0, i1, step, masked);
    else                                 nb_in_place<uint32_t>(target, brush, i0, i1, step, masked);
  }

  // ---- row rings -------------------------------------------------------------

  struct nb_job_t {
    image_t *target;
    brush_t *brush;
    bool masked;
    int n, r;
    int x0, ew;           // columns the spans cover
    int y0, y1, mid;      // rows [y0, mid) core0 downwards, [mid, y1) core1 upwards
    uint8_t *ring[2];
  };

  // spans are sorted by row: [a, b) are the ones on row y
  static void nb_find(const nb_job_t *j, int y, int &a, int &b) {
    int lo = 0, hi = j->n;
    while(lo < hi) { int m = (lo + hi) >> 1; if(nb_span(j->masked, m).y < y) lo = m + 1; else hi = m; }
    a = lo;
    for(b = a; b < j->n && nb_span(j->masked, b).y == y; b++) {}
  }

  template <typename RAW>
  static void nb_compute_row(const nb_job_t *j, int y, RAW *slot) {
    int a, b;
    nb_find(j, y, a, b);
    for(int i = a; i < b; i++) {
      nb_span_t s = nb_span(j->masked, i);
      nb_compute<RAW>(j->target, j->brush, s, slot + (s.x - j->x0));
    }
  }

  template <typename RAW>
  static void nb_store_row(const nb_job_t *j, int y, const RAW *slot) {
    int a, b;
    nb_find(j, y, a, b);
    for(int i = a; i < b; i++) {
      nb_span_t s = nb_span(j->masked, i);
      nb_store<RAW>(j->target, s.x, y, s.w, s.mask, slot + (s.x - j->x0));
    }
  }

  // one core's half: row k goes into slot k % (r + 1) and is stored once row
  // k + r is computed. The last r rows stay in the ring for nb_tail.
  template <typename RAW>
  static void nb_pass(const nb_job_t *j, int core, bool tail) {
    int slots = j->r + 1;
    RAW *ring = (RAW *)j->ring[core];
    int dir = core ? -1 : 1;
    int first = core ? j->y1 - 1 : j->y0;
    int count = core ? j->y1 - j->mid : j->mid - j->y0;
    if(!tail) {
      for(int k = 0; k < count; k++) {
        nb_compute_row<RAW>(j, first + k * dir, ring + (size_t)(k % slots) * j->ew);
        if(k >= j->r) nb_store_row<RAW>(j, first + (k - j->r) * dir, ring + (size_t)((k - j->r) % slots) * j->ew);
      }
      return;
    }
    for(int k = count > j->r ? count - j->r : 0; k < count; k++)
      nb_store_row<RAW>(j, first + k * dir, ring + (size_t)(k % slots) * j->ew);
  }

  static void nb_run(const nb_job_t *j, int core, bool tail) {
    if(j->target->pixel_format() == RGB565) nb_pass<uint16_t>(j, core, tail);
    else                                    nb_pass<uint32_t>(j, core, tail);
  }

#if PV_DUAL_CORE
  static void nb_worker(void *ctx, int i0, int i1, int step) {
    for(int i = i0; i < i1; i += step) nb_run((const nb_job_t *)ctx, i, false);
  }
#endif

  template <typename SPAN>
  static void nb_sort(int n) {
    SPAN *s = (SPAN *)_span_buf;
    auto before = [](const SPAN &a, const SPAN &b) { return a.y != b.y ? a.y < b.y : a.x < b.x; };
    if(!std::is_sorted(s, s + n, before)) std::sort(s, s + n, before);
  }

  void pv_nb_blend(image_t *target, brush_t *brush, bool masked) {
    int n = _num_spans();
    if(n <= 0) return;
    // the order spans are written in no longer matters, so walk them by row
    if(masked) nb_sort<pv_masked_span>(n);
    else       nb_sort<pv_span>(n);

    nb_job_t j = { target, brush, masked, n, brush->nb_radius(), INT_MAX, 0, 0, 0, 0, { nullptr, nullptr } };
    int x1 = INT_MIN;
    for(int i = 0; i < n; i++) {
      nb_span_t s = nb_span(masked, i);
      if(s.x < j.x0) j.x0 = s.x;
      if(s.x + s.w > x1) x1 = s.x + s.w;
    }
    j.ew = x1 - j.x0;
    j.y0 = nb_span(masked, 0).y;
    j.y1 = nb_span(masked, n - 1).y + 1;
    j.mid = j.y1;

    size_t used = nb_draw.active ? nb_draw.bytes : 0;
    size_t avail = PV_BRUSH_REGION_SIZE - used;
    size_t ring = (size_t)(j.r + 1) * j.ew * (target->pixel_format() == RGB565 ? 2 : 4);
    ring = (ring + 3) & ~(size_t)3;
    if(ring > avail) { pv_nb_in_place(target, brush, 0, n, 1, masked); return; }
    j.ring[0] = nb_region() + used;
    j.ring[1] = j.ring[0] + ring;

#if PV_DUAL_CORE
    int px = 0;
    for(int i = 0; i < n; i++) px += nb_span(masked, i).w;
    if(2 * ring <= avail && j.y1 - j.y0 >= 2 && px >= PV_DUAL_CORE_BLEND_MIN_PX) {
      // split where half the pixels are done
      int acc = 0, i = 0;
      while(i < n && 2 * (acc + nb_span(masked, i).w) <= px) acc += nb_span(masked, i++).w;
      j.mid = i < n ? nb_span(masked, i).y : j.y1;
      if(j.mid <= j.y0) j.mid = j.y0 + 1;
      if(j.mid >= j.y1) j.mid = j.y1 - 1;
      pv_parallel_rows(nb_worker, &j, 0, 2);
      nb_run(&j, 0, true);
      nb_run(&j, 1, true);
      return;
    }
#endif
    nb_run(&j, 0, false);
    nb_run(&j, 0, true);
  }

}
