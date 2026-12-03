// Neighbourhood brushes (blur, oilpaint) compute every pixel from the original
// pixels around it, never from one they have already written. Checked against
// a reference that evaluates the brush a pixel at a time on an untouched copy,
// with the coverage a recording brush captures from the same draw. Covers the
// rasteriser's tiles, solid and masked spans, both pixel formats, and (in a
// PV_DUAL_CORE build) the split across cores.

#include <functional>
#include <vector>

#include "test.hpp"
#include "image.hpp"
#include "brush.hpp"
#include "primitive.hpp"
#include "shape.hpp"

using namespace picovector;

namespace {

  // coverage per pixel: -1 untouched, 256 a solid span, else the mask byte
  struct cover_brush_t : brush_t {
    int w;
    std::vector<int> cov;
    cover_brush_t(int w, int h) : w(w), cov((size_t)w * h, -1) {}
    void blend_spans(image_t *, int i0, int i1, int step) override {
      for(int i = i0; i < i1; i += step) {
        const pv_span &s = _spans()[i];
        for(int k = 0; k < s.w; k++) cov[(size_t)s.y * w + s.x + k] = 256;
      }
    }
    void blend_masked_spans(image_t *, int i0, int i1, int step) override {
      for(int i = i0; i < i1; i += step) {
        const pv_masked_span &s = _masked_spans()[i];
        for(int k = 0; k < s.w; k++) cov[(size_t)s.y * w + s.x + k] = s.mask[k];
      }
    }
  };

  uint32_t px_at(image_t &img, int x, int y) {
    if(img.pixel_format() == RGB565) return *(uint16_t *)img.ptr(x, y);
    return *(uint32_t *)img.ptr(x, y);
  }

  void fill(image_t &img) {
    int w = (int)img.bounds().w, h = (int)img.bounds().h;
    for(int y = 0; y < h; y++)
      for(int x = 0; x < w; x++) {
        uint32_t v = (uint32_t)(x * 2654435761u) ^ (uint32_t)(y * 40503u);
        v ^= v >> 13; v *= 0x5bd1e995u; v ^= v >> 15;
        uint32_t c = (v & 0x00ffffffu) | 0xff000000u;
        if(((x / 23) + (y / 17)) & 1) c = 0xff000000u | (uint32_t)(x * 0x010203 + y * 0x030201);   // smooth patches
        if(img.pixel_format() == RGB565) *(uint16_t *)img.ptr(x, y) = pv_8888_to_565(c);
        else                             *(uint32_t *)img.ptr(x, y) = c;
      }
  }

  void check(const char *name, int w, int h, pixel_format_t fmt, brush_t *b, std::function<void(image_t &)> draw) {
    image_t img(w, h, fmt), orig(w, h, fmt), rec(w, h);
    fill(img); fill(orig);
    cover_brush_t cov(w, h);
    rec.brush(&cov); draw(rec); rec.brush(nullptr);
    img.brush(b); draw(img); img.brush(nullptr);
    int bad = 0, covered = 0;
    for(int y = 0; y < h; y++)
      for(int x = 0; x < w; x++) {
        int c = cov.cov[(size_t)y * w + x];
        uint32_t want = px_at(orig, x, y);
        if(c > 0) {
          uint8_t m = (uint8_t)c;
          uint32_t out;
          b->nb_row(&orig, x, y, 1, c == 256 ? nullptr : &m, &out);
          want = fmt == RGB565 ? pv_8888_to_565(out) : out;
          covered++;
        }
        if(px_at(img, x, y) != want) bad++;
      }
    printf("neighbourhood: %-34s %s %dx%d  %d/%d px differ\n", name, fmt == RGB565 ? "565 " : "rgba", w, h, bad, covered);
    CHECK_MSG(bad == 0 && covered > 0, name);
  }

  void cases(const char *name, brush_t *b) {
    char buf[96];
    for(pixel_format_t fmt : { RGBA8888, RGB565 }) {
      snprintf(buf, sizeof(buf), "%s AA star, 4 tiles", name);
      check(buf, 320, 240, fmt, b, [](image_t &img) {
        img.antialias(X4); img.shape(star(160, 120, 7, 115, 60)); img.antialias(OFF);
      });
      snprintf(buf, sizeof(buf), "%s star, 4 tiles", name);
      check(buf, 320, 240, fmt, b, [](image_t &img) { img.shape(star(150, 125, 5, 112, 50)); });
      snprintf(buf, sizeof(buf), "%s rectangle", name);
      check(buf, 320, 240, fmt, b, [](image_t &img) { img.rectangle(rect_t(0, 0, 320, 240)); });
      snprintf(buf, sizeof(buf), "%s circle (unsorted spans)", name);
      check(buf, 97, 71, fmt, b, [](image_t &img) { img.circle(vec2_t(47, 35), 30); });
      snprintf(buf, sizeof(buf), "%s line", name);
      check(buf, 97, 71, fmt, b, [](image_t &img) { img.line(vec2_t(90, 3), vec2_t(5, 60)); });
    }
  }

}

void test_neighbourhood() {
  { oilpaint_brush_t b(4, 200); cases("oilpaint 4", &b); }
  { oilpaint_brush_t b(2, 255); cases("oilpaint 2", &b); }
  { blur_brush_t b(1); cases("blur 1", &b); }
  { blur_brush_t b(4); cases("blur 4", &b); }
  { blur_brush_t b(40);
    check("blur 40 (one ring)", 97, 71, RGBA8888, &b, [](image_t &img) { img.rectangle(rect_t(3, 5, 89, 61)); }); }
}
