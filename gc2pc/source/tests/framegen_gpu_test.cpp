// T99z57 gc2pc_framegen test (not part of the game build): runs gc2pc_fg_gpu (runtime/patches/framegen.inc) on any WebGPU
// adapter (used on Linux with the software Vulkan driver lavapipe): pairs of pictures with known movement; the generated
// in-between picture is compared with the true half-way picture and with a plain 50/50 blend.  Writes out_*.ppm.
// Build (Linux, Dawn prebuilt package from Aurora's AURORA_DAWN_VERSION):
//   g++ -std=c++20 -O1 -I<dawn>/include framegen_gpu_test.cpp -o fgtest <dawn>/lib/libwebgpu_dawn.a -ldl -lrt -lpthread
//   VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json ./fgtest 1280 720
#include <webgpu/webgpu_cpp.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <string>
#include <chrono>
#define GC2PC_FG_GPU_ONLY
#include "../runtime/patches/framegen.inc"

static wgpu::Instance inst;
static wgpu::Device dev;

static void wait_until(bool& done) { while (!done) { inst.ProcessEvents(); } }

// procedural scene at time t (in pixels of camera pan): textured background moving by pan, a box moving by obj,
// a static HUD bar.  Values 0..255 RGBA (BGRA order written for BGRA8).
static float hashf(int x, int y) { unsigned h = (unsigned)x * 374761393u + (unsigned)y * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; return (float)((h ^ (h >> 16)) & 0xffff) / 65535.f; }
static float noise(float x, float y) {
  int xi = (int)std::floor(x), yi = (int)std::floor(y); float fx = x - xi, fy = y - yi;
  fx = fx * fx * (3 - 2 * fx); fy = fy * fy * (3 - 2 * fy);
  float a = hashf(xi, yi), b = hashf(xi + 1, yi), c = hashf(xi, yi + 1), d = hashf(xi + 1, yi + 1);
  return a + (b - a) * fx + (c - a) * fy + (a - b - c + d) * fx * fy;
}
static void bg(float x, float y, float* c) {
  float n = 0.5f * noise(x / 40.f, y / 40.f) + 0.3f * noise(x / 12.f, y / 12.f) + 0.2f * noise(x / 4.f, y / 4.f);
  bool stripe = ((int)std::floor(x / 64.f) + (int)std::floor(y / 64.f)) & 1;
  c[0] = n * (stripe ? 0.9f : 0.5f); c[1] = n * 0.8f; c[2] = (1 - n) * (stripe ? 0.4f : 0.8f);
}
static std::vector<uint8_t> scene(int W, int H, float panx, float pany, float objx, float objy) {
  std::vector<uint8_t> img((size_t)W * H * 4);
  for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
    float c[3]; bg(x + panx, y + pany, c);
    float bx = x - (W * 0.3f + objx), by = y - (H * 0.4f + objy);
    if (bx >= 0 && bx < W * 0.15f && by >= 0 && by < H * 0.25f) {   // moving box with its own pattern
      float n = 0.6f * noise(bx / 24.f, by / 24.f) + 0.4f * noise(bx / 6.f, by / 6.f); c[0] = 0.95f * n; c[1] = 0.2f + 0.5f * n; c[2] = 0.1f + 0.3f * (bx < 6 || by < 6);
    }
    if (y > H - H / 12 && x < W / 3) {   // static HUD with text-like pattern
      bool on = ((x / 3) % 5 != 0) && ((y / 2) % 3 != 0) && hashf(x / 9, y / 9) > 0.4f;
      c[0] = c[1] = c[2] = on ? 1.f : 0.05f;
    }
    uint8_t* o = &img[((size_t)y * W + x) * 4];
    o[0] = (uint8_t)(std::min(1.f, c[2]) * 255); o[1] = (uint8_t)(std::min(1.f, c[1]) * 255); o[2] = (uint8_t)(std::min(1.f, c[0]) * 255); o[3] = 255;   // BGRA
  }
  return img;
}

static wgpu::Texture upload(int W, int H, const std::vector<uint8_t>& px) {
  const wgpu::TextureDescriptor d{.usage = wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding,
                                  .dimension = wgpu::TextureDimension::e2D, .size = {(uint32_t)W, (uint32_t)H, 1},
                                  .format = wgpu::TextureFormat::BGRA8Unorm, .mipLevelCount = 1, .sampleCount = 1};
  wgpu::Texture t = dev.CreateTexture(&d);
  const wgpu::TexelCopyTextureInfo dst{.texture = t};
  const wgpu::TexelCopyBufferLayout lay{.offset = 0, .bytesPerRow = (uint32_t)W * 4, .rowsPerImage = (uint32_t)H};
  const wgpu::Extent3D ext{(uint32_t)W, (uint32_t)H, 1};
  dev.GetQueue().WriteTexture(&dst, px.data(), px.size(), &lay, &ext);
  return t;
}

static std::vector<uint8_t> readback(const wgpu::Texture& t, int W, int H) {
  const uint32_t bpr = ((uint32_t)W * 4 + 255) & ~255u;
  const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead, .size = (uint64_t)bpr * H};
  wgpu::Buffer b = dev.CreateBuffer(&bd);
  wgpu::CommandEncoder e = dev.CreateCommandEncoder();
  const wgpu::TexelCopyTextureInfo s{.texture = t};
  const wgpu::TexelCopyBufferInfo d{.layout = {.offset = 0, .bytesPerRow = bpr, .rowsPerImage = (uint32_t)H}, .buffer = b};
  const wgpu::Extent3D ext{(uint32_t)W, (uint32_t)H, 1};
  e.CopyTextureToBuffer(&s, &d, &ext);
  wgpu::CommandBuffer cb = e.Finish();
  dev.GetQueue().Submit(1, &cb);
  bool done = false;
  b.MapAsync(wgpu::MapMode::Read, 0, (size_t)bpr * H, wgpu::CallbackMode::AllowProcessEvents,
             [&](wgpu::MapAsyncStatus st, wgpu::StringView msg) { if (st != wgpu::MapAsyncStatus::Success) printf("map failed\n"); done = true; });
  wait_until(done);
  const uint8_t* p = (const uint8_t*)b.GetConstMappedRange();
  std::vector<uint8_t> out((size_t)W * H * 4);
  for (int y = 0; y < H; y++) memcpy(&out[(size_t)y * W * 4], p + (size_t)y * bpr, (size_t)W * 4);
  b.Unmap();
  return out;
}

static std::vector<uint8_t> readraw(const wgpu::Texture& t, int W, int H, int bpp) {
  const uint32_t bpr = ((uint32_t)W * bpp + 255) & ~255u;
  const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead, .size = (uint64_t)bpr * H};
  wgpu::Buffer b = dev.CreateBuffer(&bd);
  wgpu::CommandEncoder e = dev.CreateCommandEncoder();
  const wgpu::TexelCopyTextureInfo s{.texture = t};
  const wgpu::TexelCopyBufferInfo d{.layout = {.offset = 0, .bytesPerRow = bpr, .rowsPerImage = (uint32_t)H}, .buffer = b};
  const wgpu::Extent3D ext{(uint32_t)W, (uint32_t)H, 1};
  e.CopyTextureToBuffer(&s, &d, &ext);
  wgpu::CommandBuffer cb = e.Finish(); dev.GetQueue().Submit(1, &cb);
  bool done = false;
  b.MapAsync(wgpu::MapMode::Read, 0, (size_t)bpr * H, wgpu::CallbackMode::AllowProcessEvents, [&](wgpu::MapAsyncStatus, wgpu::StringView) { done = true; });
  wait_until(done);
  const uint8_t* p = (const uint8_t*)b.GetConstMappedRange();
  std::vector<uint8_t> out((size_t)W * H * bpp);
  for (int y = 0; y < H; y++) memcpy(&out[(size_t)y * W * bpp], p + (size_t)y * bpr, (size_t)W * bpp);
  b.Unmap(); return out;
}
static void dump(const char* fn, const std::vector<uint8_t>& v) { FILE* f = fopen(fn, "wb"); fwrite(v.data(), 1, v.size(), f); fclose(f); }
static void save_ppm(const char* fn, const std::vector<uint8_t>& img, int W, int H) {
  FILE* f = fopen(fn, "wb"); fprintf(f, "P6\n%d %d\n255\n", W, H);
  for (size_t i = 0; i < (size_t)W * H; i++) { fputc(img[i * 4 + 2], f); fputc(img[i * 4 + 1], f); fputc(img[i * 4 + 0], f); }
  fclose(f);
}
// mean abs error (0..255) over a margin-trimmed area; also a separate figure for the moving box and for the HUD
static double mae(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int W, int H, int x0, int y0, int x1, int y1) {
  double s = 0; size_t n = 0;
  for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) for (int k = 0; k < 3; k++) { s += std::abs((int)a[((size_t)y * W + x) * 4 + k] - (int)b[((size_t)y * W + x) * 4 + k]); n++; }
  return s / n;
}

int main(int argc, char** argv) {
  const wgpu::InstanceDescriptor idesc{};
  inst = wgpu::CreateInstance(&idesc);
  wgpu::Adapter adapter;
  { bool done = false; const wgpu::RequestAdapterOptions o{.backendType = wgpu::BackendType::Vulkan};
    inst.RequestAdapter(&o, wgpu::CallbackMode::AllowProcessEvents, [&](wgpu::RequestAdapterStatus st, wgpu::Adapter a, wgpu::StringView msg) {
      if (st == wgpu::RequestAdapterStatus::Success) adapter = std::move(a); else printf("adapter: %.*s\n", (int)msg.length, msg.data); done = true; });
    wait_until(done); }
  if (!adapter) return 1;
  wgpu::DeviceDescriptor dd{};
  dd.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType t, wgpu::StringView m) { printf("WebGPU ERROR %d: %.*s\n", (int)t, (int)m.length, m.data); exit(2); });
  { bool done = false;
    adapter.RequestDevice(&dd, wgpu::CallbackMode::AllowProcessEvents, [&](wgpu::RequestDeviceStatus st, wgpu::Device d, wgpu::StringView msg) {
      if (st == wgpu::RequestDeviceStatus::Success) dev = std::move(d); else printf("device: %.*s\n", (int)msg.length, msg.data); done = true; });
    wait_until(done); }
  if (!dev) return 1;
  wgpu::AdapterInfo ai; adapter.GetInfo(&ai); printf("adapter: %.*s\n", (int)ai.device.length, ai.device.data);

  gc2pc_fg_gpu::Gpu g;
  if (!g.init(dev, wgpu::TextureFormat::BGRA8Unorm)) { printf("init failed\n"); return 1; }
  const int W = argc > 1 ? atoi(argv[1]) : 640, H = argc > 2 ? atoi(argv[2]) : 360;
  g.resize(W, H);
  struct Case { const char* name; float pan0x, pan0y, pan1x, pan1y, ob0x, ob0y, ob1x, ob1y; };
  const float s = H / 360.f;
  const Case cases[] = {
    {"still", 0, 0, 0, 0, 0, 0, 0, 0},
    {"pan 8px", 0, 0, 8 * s, 0, 0, 0, 8 * s, 0},
    {"pan 24px diag + box", 0, 0, 24 * s, 10 * s, 0, 0, -20 * s, 6 * s},
    {"pan 48px + box", 0, 0, 48 * s, -6 * s, 0, 0, 30 * s, 20 * s},
    {"box only 16px", 0, 0, 0, 0, 0, 0, 16 * s, -8 * s},
  };
  int ci = 0; bool fail = false;
  for (const Case& c : cases) {
    auto A = scene(W, H, c.pan0x, c.pan0y, c.ob0x, c.ob0y);
    auto B = scene(W, H, c.pan1x, c.pan1y, c.ob1x, c.ob1y);
    auto T = scene(W, H, (c.pan0x + c.pan1x) / 2, (c.pan0y + c.pan1y) / 2, (c.ob0x + c.ob1x) / 2, (c.ob0y + c.ob1y) / 2);
    wgpu::Texture ta = upload(W, H, A), tb = upload(W, H, B);
    g.havePrev = false;
    auto t0 = std::chrono::steady_clock::now();
    wgpu::CommandEncoder e = dev.CreateCommandEncoder();
    g.push(e, ta);
    const bool had = g.push(e, tb);
    g.synth(e);
    wgpu::CommandBuffer cb = e.Finish(); dev.GetQueue().Submit(1, &cb);
    auto M = readback(g.mid.t, W, H);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::vector<uint8_t> blend(A.size()); for (size_t i = 0; i < A.size(); i++) blend[i] = (uint8_t)((A[i] + B[i] + 1) / 2);
    const int m = (int)(52 * s);   // ignore the edges where new picture comes in
    double eg = mae(M, T, W, H, m, m, W - m, H - m), eb = mae(blend, T, W, H, m, m, W - m, H - m);
    double hud = mae(M, T, W, H, 0, H - H / 12 + 1, W / 3, H);
    printf("%-22s had=%d  generated vs true: %5.2f   plain blend vs true: %5.2f   HUD: %5.2f   (%.0f ms on the software GPU)\n", c.name, had, eg, eb, hud, ms);
    char fn[64];
    snprintf(fn, sizeof fn, "vc_%d_%ux%u.raw", ci, g.vc.w, g.vc.h); dump(fn, readraw(g.vc.t, g.vc.w, g.vc.h, 8));
    snprintf(fn, sizeof fn, "vq_%d_%ux%u.raw", ci, g.vq.w, g.vq.h); dump(fn, readraw(g.vq.t, g.vq.w, g.vq.h, 8));
    snprintf(fn, sizeof fn, "vs_%d_%ux%u.raw", ci, g.vs.w, g.vs.h); dump(fn, readraw(g.vs.t, g.vs.w, g.vs.h, 8));
    snprintf(fn, sizeof fn, "out_%d_gen.ppm", ci); save_ppm(fn, M, W, H);
    snprintf(fn, sizeof fn, "out_%d_true.ppm", ci); save_ppm(fn, T, W, H);
    snprintf(fn, sizeof fn, "out_%d_blend.ppm", ci); save_ppm(fn, blend, W, H);
    if (std::string(c.name) != "still" && eg > eb * 0.6) fail = true;
    if (hud > 3.0) fail = true;
    ci++;
  }
  printf(fail ? "RESULT: NOT GOOD ENOUGH\n" : "RESULT: OK\n");
  return fail ? 3 : 0;
}
