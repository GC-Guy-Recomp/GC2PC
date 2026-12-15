/* gc2pc_framegen (T99z57): gc2pc's own frame generation, the way Lossless Scaling does it, inside the renderer.
 *
 * For every real frame N the renderer keeps a copy of the picture (before the F1 menu / FPS counter are drawn on it) and a
 * small grey-scale copy at 1/4 and 1/16 size.  With frame N-1 still kept, it works out how each part of the picture moved
 * between N-1 and N (block matching: coarse search on the 1/16 copy, refined on the 1/4 copy, then each block takes the best
 * of its neighbours' movements), and draws the picture half-way along that movement (each pixel also checks "did not move"
 * and keeps whichever matches better, so a still HUD stays sharp).  The in-between picture is shown first, then frame N
 * half a frame later.  The menu and counters are drawn on both.  60 real frames -> 120 shown.
 *
 * Pacing: the real frame waits on the render worker until half the measured frame time has passed, while the worker has
 * nothing else to do (gc2pc_fg_pump in render_worker.cpp).  If more work is waiting it is done first.
 * Frame generation pauses (real frames only) when the display cannot show twice the game's frame rate (refresh rate below
 * 1.85x the frame rate) or the game runs below 20 fps.
 *
 * Inserted into lib/aurora.cpp (anonymous namespace, before shutdown) by CMakeLists.txt.  GC2PC_NO_FRAMEGEN=1: never on.
 * The GPU part (gc2pc_fg_gpu) uses only WebGPU, so tests can run it on its own (define GC2PC_FG_GPU_ONLY). */
namespace gc2pc_fg_gpu {
inline constexpr const char* kShader = R"WGSL(
struct VO { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@vertex fn vs(@builtin(vertex_index) i: u32) -> VO {
  var o: VO;
  let x = f32((i << 1u) & 2u);
  let y = f32(i & 2u);
  o.pos = vec4f(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0);
  o.uv = vec2f(x, y);
  return o;
}
@group(0) @binding(0) var smp: sampler;
@group(0) @binding(1) var t0: texture_2d<f32>;
@group(0) @binding(2) var t1: texture_2d<f32>;
@group(0) @binding(3) var t2: texture_2d<f32>;

fn luma(c: vec3f) -> f32 { return dot(c, vec3f(0.299, 0.587, 0.114)); }

// 1/4 size grey picture: each output texel averages the 4x4 input texels under it (4 bilinear taps)
@fragment fn fs_luma(in: VO) -> @location(0) vec4f {
  let d = 1.0 / vec2f(textureDimensions(t0));
  var a = luma(textureSampleLevel(t0, smp, in.uv + vec2f(-d.x, -d.y), 0.0).rgb);
  a += luma(textureSampleLevel(t0, smp, in.uv + vec2f(d.x, -d.y), 0.0).rgb);
  a += luma(textureSampleLevel(t0, smp, in.uv + vec2f(-d.x, d.y), 0.0).rgb);
  a += luma(textureSampleLevel(t0, smp, in.uv + vec2f(d.x, d.y), 0.0).rgb);
  return vec4f(a * 0.25, 0.0, 0.0, 1.0);
}
@fragment fn fs_down(in: VO) -> @location(0) vec4f {
  let d = 1.0 / vec2f(textureDimensions(t0));
  var a = textureSampleLevel(t0, smp, in.uv + vec2f(-d.x, -d.y), 0.0).r;
  a += textureSampleLevel(t0, smp, in.uv + vec2f(d.x, -d.y), 0.0).r;
  a += textureSampleLevel(t0, smp, in.uv + vec2f(-d.x, d.y), 0.0).r;
  a += textureSampleLevel(t0, smp, in.uv + vec2f(d.x, d.y), 0.0).r;
  return vec4f(a * 0.25, 0.0, 0.0, 1.0);
}

// How well "moved by m" fits around p: the earlier picture at p - m/2 against the later one at p + m/2, 3x3 texels.
// m and p are in picture units (0..1), so a movement means the same at every size.
fn sad3(p: vec2f, m: vec2f, px: vec2f) -> f32 {
  var c = 0.0;
  for (var j = -1; j <= 1; j++) {
    for (var i = -1; i <= 1; i++) {
      let o = vec2f(f32(i), f32(j)) * px;
      c += abs(textureSampleLevel(t0, smp, p + o - m * 0.5, 0.0).r - textureSampleLevel(t1, smp, p + o + m * 0.5, 0.0).r);
    }
  }
  return c;
}
// small cost per texel of movement: in flat areas (any movement fits) the smallest one wins
fn pen(m: vec2f, dim: vec2f, k: f32) -> f32 { return k * length(m * dim); }

// 1/16 size: every movement up to r texels (r = 15% of the height, 4..8 texels), then half a texel either way
@fragment fn fs_coarse(in: VO) -> @location(0) vec4f {
  let dim = vec2f(textureDimensions(t0));
  let px = 1.0 / dim;
  let r = clamp(i32(ceil(dim.y * 0.15)), 4, 8);
  var best = vec2f(0.0);
  var bc = sad3(in.uv, best, px);
  for (var y = -r; y <= r; y++) {
    for (var x = -r; x <= r; x++) {
      let m = vec2f(f32(x), f32(y)) * px;
      let c = sad3(in.uv, m, px) + pen(m, dim, 0.004);
      if (c < bc) { bc = c; best = m; }
    }
  }
  let base = best;
  for (var y = -1; y <= 1; y++) {
    for (var x = -1; x <= 1; x++) {
      if (x == 0 && y == 0) { continue; }
      let m = base + vec2f(f32(x), f32(y)) * 0.5 * px;
      let c = sad3(in.uv, m, px) + pen(m, dim, 0.004);
      if (c < bc) { bc = c; best = m; }
    }
  }
  return vec4f(best, bc, 1.0);
}

// 1/4 size: start from the coarse movement here and in the 4 neighbouring coarse blocks, then refine by 2, 1, 1/2 and 1/4 texel
@fragment fn fs_fine(in: VO) -> @location(0) vec4f {
  let dim = vec2f(textureDimensions(t0));
  let px = 1.0 / dim;
  let cd = vec2i(textureDimensions(t2));
  let ci = clamp(vec2i(in.uv * vec2f(cd)), vec2i(0), cd - 1);
  var offs = array<vec2i, 5>(vec2i(0, 0), vec2i(1, 0), vec2i(-1, 0), vec2i(0, 1), vec2i(0, -1));
  var best = vec2f(0.0);
  var bc = sad3(in.uv, best, px);
  for (var k = 0; k < 5; k++) {
    let m = textureLoad(t2, clamp(ci + offs[k], vec2i(0), cd - 1), 0).xy;
    let c = sad3(in.uv, m, px) + pen(m, dim, 0.002);
    if (c < bc) { bc = c; best = m; }
  }
  var step = 2.0;
  for (var s = 0; s < 4; s++) {
    let base = best;
    for (var y = -1; y <= 1; y++) {
      for (var x = -1; x <= 1; x++) {
        if (x == 0 && y == 0) { continue; }
        let m = base + vec2f(f32(x), f32(y)) * step * px;
        let c = sad3(in.uv, m, px) + pen(m, dim, 0.002);
        if (c < bc) { bc = c; best = m; }
      }
    }
    step = step * 0.5;
  }
  return vec4f(best, bc, 1.0);
}

// 1/16 and 1/4 size: each block takes whichever of its 3x3 neighbours' movements fits it best (removes stray movements)
@fragment fn fs_smooth(in: VO) -> @location(0) vec4f {
  let dim = vec2f(textureDimensions(t0));
  let px = 1.0 / dim;
  let qd = vec2i(textureDimensions(t2));
  let qi = clamp(vec2i(in.uv * vec2f(qd)), vec2i(0), qd - 1);
  var best = textureLoad(t2, qi, 0).xy;
  var bc = 1e9;
  for (var y = -1; y <= 1; y++) {
    for (var x = -1; x <= 1; x++) {
      let m = textureLoad(t2, clamp(qi + vec2i(x, y), vec2i(0), qd - 1), 0).xy;
      let c = sad3(in.uv, m, px) + pen(m, dim, 0.002);
      if (c < bc) { bc = c; best = m; }
    }
  }
  return vec4f(best, bc, 1.0);
}

// full size: the in-between picture.  Per pixel: the block's movement (smooth and sharp-edged versions) or no movement,
// whichever matches better over a 5-pixel cross; no movement gets a 10% head start (still HUD, text)
fn cdiff(p: vec2f, m: vec2f) -> f32 {
  return dot(abs(textureSampleLevel(t0, smp, p - m * 0.5, 0.0).rgb - textureSampleLevel(t1, smp, p + m * 0.5, 0.0).rgb), vec3f(1.0));
}
fn cost5(p: vec2f, m: vec2f, px: vec2f) -> f32 {
  return cdiff(p, m) + cdiff(p + vec2f(px.x, 0.0), m) + cdiff(p - vec2f(px.x, 0.0), m) + cdiff(p + vec2f(0.0, px.y), m) + cdiff(p - vec2f(0.0, px.y), m);
}
@fragment fn fs_synth(in: VO) -> @location(0) vec4f {
  let px = 1.0 / vec2f(textureDimensions(t0));
  let qd = vec2i(textureDimensions(t2));
  let mb = textureSampleLevel(t2, smp, in.uv, 0.0).xy;
  let mn = textureLoad(t2, clamp(vec2i(in.uv * vec2f(qd)), vec2i(0), qd - 1), 0).xy;
  var m = vec2f(0.0);
  var bc = cost5(in.uv, m, px) * 0.9;
  let c1 = cost5(in.uv, mb, px);
  if (c1 < bc) { bc = c1; m = mb; }
  let c2 = cost5(in.uv, mn, px);
  if (c2 < bc) { bc = c2; m = mn; }
  let a = textureSampleLevel(t0, smp, in.uv - m * 0.5, 0.0).rgb;
  let b = textureSampleLevel(t1, smp, in.uv + m * 0.5, 0.0).rgb;
  // nothing fits (a part that appears or disappears, or moves too fast): fade to the plain 50/50 mix, as Lossless Scaling does
  let still = mix(textureSampleLevel(t0, smp, in.uv, 0.0).rgb, textureSampleLevel(t1, smp, in.uv, 0.0).rgb, 0.5);
  return vec4f(mix(mix(a, b, 0.5), still, smoothstep(0.6, 1.5, bc)), 1.0);
}
)WGSL";

struct Tex {
  wgpu::Texture t;
  wgpu::TextureView v;
  uint32_t w = 0, h = 0;
};

struct Gpu {
  wgpu::Device dev;
  wgpu::TextureFormat fmt = wgpu::TextureFormat::Undefined;
  wgpu::Sampler lin;
  wgpu::RenderPipeline pLuma, pDown, pCoarse, pFine, pSmooth, pSynth;
  Tex frame[2], lq[2], lc[2], vc, vc2, vq, vs, mid;
  uint32_t w = 0, h = 0;
  int cur = 0;
  bool havePrev = false;
  bool failed = false;

  Tex make(uint32_t tw, uint32_t th, wgpu::TextureFormat f, wgpu::TextureUsage u, const char* label) const {
    Tex r;
    r.w = tw ? tw : 1;
    r.h = th ? th : 1;
    const wgpu::TextureDescriptor d{
        .label = label,
        .usage = u,
        .dimension = wgpu::TextureDimension::e2D,
        .size = {r.w, r.h, 1},
        .format = f,
        .mipLevelCount = 1,
        .sampleCount = 1,
    };
    r.t = dev.CreateTexture(&d);
    r.v = r.t.CreateView();
    return r;
  }

  bool init(const wgpu::Device& device, wgpu::TextureFormat format) {
    dev = device;
    fmt = format;
    wgpu::ShaderSourceWGSL src{};
    src.code = kShader;
    const wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = "gc2pc frame generation"};
    const wgpu::ShaderModule mod = dev.CreateShaderModule(&md);
    if (!mod) return false;
    const auto pipe = [&](const char* entry, wgpu::TextureFormat target) {
      const wgpu::ColorTargetState ct{.format = target, .writeMask = wgpu::ColorWriteMask::All};
      const wgpu::FragmentState fs{.module = mod, .entryPoint = entry, .targetCount = 1, .targets = &ct};
      const wgpu::RenderPipelineDescriptor pd{
          .label = entry,
          .layout = nullptr,
          .vertex = wgpu::VertexState{.module = mod, .entryPoint = "vs"},
          .primitive = wgpu::PrimitiveState{.topology = wgpu::PrimitiveTopology::TriangleList},
          .multisample = wgpu::MultisampleState{.count = 1, .mask = UINT32_MAX},
          .fragment = &fs,
      };
      return dev.CreateRenderPipeline(&pd);
    };
    pLuma = pipe("fs_luma", wgpu::TextureFormat::R16Float);
    pDown = pipe("fs_down", wgpu::TextureFormat::R16Float);
    pCoarse = pipe("fs_coarse", wgpu::TextureFormat::RGBA16Float);
    pFine = pipe("fs_fine", wgpu::TextureFormat::RGBA16Float);
    pSmooth = pipe("fs_smooth", wgpu::TextureFormat::RGBA16Float);
    pSynth = pipe("fs_synth", fmt);
    const wgpu::SamplerDescriptor sd{
        .label = "gc2pc frame generation",
        .addressModeU = wgpu::AddressMode::ClampToEdge,
        .addressModeV = wgpu::AddressMode::ClampToEdge,
        .addressModeW = wgpu::AddressMode::ClampToEdge,
        .magFilter = wgpu::FilterMode::Linear,
        .minFilter = wgpu::FilterMode::Linear,
        .mipmapFilter = wgpu::MipmapFilterMode::Nearest,
    };
    lin = dev.CreateSampler(&sd);
    return pLuma && pDown && pCoarse && pFine && pSmooth && pSynth && lin;
  }

  void release() {   /* frees the video memory (frame generation turned off) */
    for (int i = 0; i < 2; i++) frame[i] = lq[i] = lc[i] = Tex{};
    vc = vc2 = vq = vs = mid = Tex{};
    w = h = 0;
    havePrev = false;
  }

  void resize(uint32_t nw, uint32_t nh) {
    w = nw;
    h = nh;
    havePrev = false;
    const auto RT = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    const uint32_t qw = (w + 3) / 4, qh = (h + 3) / 4, cw = (qw + 3) / 4, ch = (qh + 3) / 4;
    for (int i = 0; i < 2; i++) {
      frame[i] = make(w, h, fmt, wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::TextureBinding,
                      "gc2pc frame generation: kept frame");
      lq[i] = make(qw, qh, wgpu::TextureFormat::R16Float, RT, "gc2pc frame generation: 1/4 grey");
      lc[i] = make(cw, ch, wgpu::TextureFormat::R16Float, RT, "gc2pc frame generation: 1/16 grey");
    }
    vc = make(cw, ch, wgpu::TextureFormat::RGBA16Float, RT, "gc2pc frame generation: coarse movement");
    vc2 = make(cw, ch, wgpu::TextureFormat::RGBA16Float, RT, "gc2pc frame generation: coarse movement (cleaned)");
    vq = make(qw, qh, wgpu::TextureFormat::RGBA16Float, RT, "gc2pc frame generation: movement");
    vs = make(qw, qh, wgpu::TextureFormat::RGBA16Float, RT, "gc2pc frame generation: movement (cleaned)");
    mid = make(w, h, fmt, RT, "gc2pc frame generation: in-between frame");
  }

  void pass(const wgpu::CommandEncoder& enc, const wgpu::RenderPipeline& p, const Tex& dst, const Tex* a, const Tex* b = nullptr,
            const Tex* c = nullptr) const {
    wgpu::BindGroupEntry e[4];
    uint32_t n = 0;
    e[n++] = wgpu::BindGroupEntry{.binding = 0, .sampler = lin};
    for (const Tex* s : {a, b, c}) {
      if (s) {
        e[n] = wgpu::BindGroupEntry{.binding = n, .textureView = s->v};
        n++;
      }
    }
    const wgpu::BindGroupDescriptor bd{.layout = p.GetBindGroupLayout(0), .entryCount = n, .entries = e};
    const wgpu::BindGroup bg = dev.CreateBindGroup(&bd);
    const wgpu::RenderPassColorAttachment ca{
        .view = dst.v,
        .loadOp = wgpu::LoadOp::Clear,
        .storeOp = wgpu::StoreOp::Store,
        .clearValue = {0.0, 0.0, 0.0, 1.0},
    };
    const wgpu::RenderPassDescriptor rp{.label = "gc2pc frame generation", .colorAttachmentCount = 1, .colorAttachments = &ca};
    const wgpu::RenderPassEncoder pe = enc.BeginRenderPass(&rp);
    pe.SetPipeline(p);
    pe.SetBindGroup(0, bg, 0, nullptr);
    pe.Draw(3);
    pe.End();
  }

  /* keeps a copy of src (w x h, format fmt) as the newest frame and builds its grey copies; true when an older frame is kept too */
  bool push(const wgpu::CommandEncoder& enc, const wgpu::Texture& src) {
    cur ^= 1;
    const wgpu::TexelCopyTextureInfo s{.texture = src};
    const wgpu::TexelCopyTextureInfo d{.texture = frame[cur].t};
    const wgpu::Extent3D ext{w, h, 1};
    enc.CopyTextureToTexture(&s, &d, &ext);
    pass(enc, pLuma, lq[cur], &frame[cur]);
    pass(enc, pDown, lc[cur], &lq[cur]);
    const bool had = havePrev;
    havePrev = true;
    return had;
  }

  /* the in-between picture of the two kept frames, into mid */
  void synth(const wgpu::CommandEncoder& enc) const {
    const int p = cur ^ 1;
    pass(enc, pCoarse, vc, &lc[p], &lc[cur]);
    pass(enc, pSmooth, vc2, &lc[p], &lc[cur], &vc);
    pass(enc, pFine, vq, &lq[p], &lq[cur], &vc2);
    pass(enc, pSmooth, vs, &lq[p], &lq[cur], &vq);
    pass(enc, pSynth, mid, &frame[p], &frame[cur], &vs);
  }
};
} // namespace gc2pc_fg_gpu

#ifndef GC2PC_FG_GPU_ONLY
namespace gc2pc_fg {
using Clock = std::chrono::steady_clock;
std::atomic<int> g_want{0};          /* F1 setting (game thread) */
std::atomic<int> g_repeat{0};        /* 1: show the real frame twice (pacing test, no in-between picture) */
std::atomic<float> g_refresh{0.f};   /* display refresh rate, Hz (game thread) */
std::atomic<int> g_status{0};        /* 0 off, 1 generating, 2 on but paused (see g_reason), 3 not available */
std::atomic<int> g_reason{0};        /* with status 2: 1 display refresh below 1.85x the frame rate, 2 below 20 fps, 0 starting */
std::atomic<unsigned> g_nReal{0}, g_nGen{0};   /* frames shown, counted since the start */
gc2pc_fg_gpu::Gpu g_gpu;
Clock::time_point g_last{}, g_due{};
double g_intervalMs = 16.7;
bool g_pending = false;
unsigned g_late = 0, g_logReal = 0, g_logGen = 0;   /* for the log line every 10 s */
Clock::time_point g_logAt{};
imgui::DrawData g_pendingUi;
webgpu::Viewport g_pendingVp{};

bool env_off() {
  static const int off = getenv("GC2PC_NO_FRAMEGEN") != nullptr ? 1 : 0;
  return off != 0;
}

wgpu::RenderPipeline copy_pipeline() {
  const int g = gc2pc_copy_gamma;
  return (g == 1 || g == 2) && webgpu::g_CopyPipelineGamma[g - 1] ? webgpu::g_CopyPipelineGamma[g - 1] : webgpu::g_CopyPipeline;
}

/* the present pass of the original end_frame (copy + menu/counters), for any source picture */
void draw_to(const wgpu::CommandEncoder& encoder, const wgpu::TextureView& view, const wgpu::TextureView& src,
             const webgpu::Viewport& viewport, const imgui::DrawData& ui) {
  webgpu::TextureWithSampler tws{};
  tws.view = src;
  tws.sampler = g_gpu.lin;
  const wgpu::BindGroup bg = webgpu::create_copy_bind_group(tws);
  const uint32_t sw = webgpu::g_graphicsConfig.surfaceConfiguration.width, sh = webgpu::g_graphicsConfig.surfaceConfiguration.height;
  {
    const wgpu::RenderPassColorAttachment ca{.view = view, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store};
    const wgpu::RenderPassDescriptor rp{.label = "EFB copy render pass (gc2pc frame generation)", .colorAttachmentCount = 1, .colorAttachments = &ca};
    const auto pass = encoder.BeginRenderPass(&rp);
    pass.SetPipeline(copy_pipeline());
    pass.SetBindGroup(0, bg, 0, nullptr);
    set_present_viewport(pass, viewport, sw, sh);
    pass.Draw(3);
    pass.End();
  }
  {
    const wgpu::RenderPassColorAttachment ca{.view = view, .loadOp = wgpu::LoadOp::Load, .storeOp = wgpu::StoreOp::Store};
    const wgpu::RenderPassDescriptor rp{.label = "ImGui render pass (gc2pc frame generation)", .colorAttachmentCount = 1, .colorAttachments = &ca};
    const auto pass = encoder.BeginRenderPass(&rp);
    pass.SetViewport(0.f, 0.f, static_cast<float>(sw), static_cast<float>(sh), 0.f, 1.f);
    imgui::render(pass, ui);
    pass.End();
  }
}

bool acquire(wgpu::Texture& tex, wgpu::TextureView& view) {
  auto st = wgpu::SurfaceGetCurrentTextureStatus::Error;
  {
    window::SurfaceLock lock;
    if (window::is_presentable() && g_surface) {
      wgpu::SurfaceTexture s;
      g_surface.GetCurrentTexture(&s);
      st = s.status;
      if (st == wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal) {
        tex = std::move(s.texture);
        view = tex.CreateView();
      }
    }
  }
  if (view) return true;
  if (st == wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal || st == wgpu::SurfaceGetCurrentTextureStatus::Outdated) {
    window::push_custom_event(window::CustomEvent::RefreshSurface);
  } else if (st == wgpu::SurfaceGetCurrentTextureStatus::Lost) {
    webgpu::release_surface();
  }
  return false;
}

bool present() {
  wgpu::ConvertibleStatus status = wgpu::Status::Error;
  {
    window::SurfaceLock lock;
    if (window::is_presentable() && g_surface) status = g_surface.Present();
  }
  if (!status) {
    webgpu::release_surface();
    return false;
  }
  return true;
}

/* aurora::shutdown: no WebGPU objects may outlive the device */
void shutdown() {
  gfx::render_worker::gc2pc_fg_pump_hook = nullptr;
  g_pending = false;
  g_pendingUi = {};
  g_gpu = gc2pc_fg_gpu::Gpu{};
}

/* the real frame that waits after its in-between picture */
void present_pending(bool late = false) {
  if (!g_pending) return;
  if (late) g_late++;
  g_pending = false;
  wgpu::Texture tex;
  wgpu::TextureView view;
  if (acquire(tex, view) && g_gpu.havePrev) {
    const wgpu::CommandEncoderDescriptor ed{.label = "gc2pc frame generation: real frame"};
    const wgpu::CommandEncoder enc = g_device.CreateCommandEncoder(&ed);
    draw_to(enc, view, g_gpu.frame[g_gpu.cur].v, g_pendingVp, g_pendingUi);
    const wgpu::CommandBuffer buf = enc.Finish();
    g_queue.Submit(1, &buf);
    if (present()) {
      gfx::after_present();
      g_nReal.fetch_add(1, std::memory_order_relaxed);
    }
  }
  g_pendingUi = {};
}

/* render worker, before it takes the next piece of work: show the waiting real frame when it is due (idle: wait for it) */
void pump(bool idle) {
  if (!g_pending) return;
  const auto now = Clock::now();
  if (now < g_due) {
    if (!idle) return;
    SDL_DelayPrecise(static_cast<Uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(g_due - now).count()));
  }
  present_pending();
}

/* called by end_frame's present step with the surface texture already acquired; false = present as before */
bool frame(wgpu::CommandEncoder& encoder, const webgpu::Viewport& viewport, const imgui::DrawData& ui,
           std::vector<gfx::AfterSubmitCallback>& callbacks, const wgpu::TextureView& view, bool rml) {
  present_pending(true);   /* late: the next real frame is already here */
  const auto now = Clock::now();
  if (g_last.time_since_epoch().count() != 0) {
    const double ms = std::chrono::duration<double, std::milli>(now - g_last).count();
    if (ms > 0.5 && ms < 250.0) g_intervalMs = g_intervalMs * 0.8 + ms * 0.2;
  }
  g_last = now;
  const int want = g_want.load(std::memory_order_relaxed);
  if (!want || rml || env_off() || g_gpu.failed) {
    if (g_gpu.w) g_gpu.release();
    g_status.store(want ? 3 : 0, std::memory_order_relaxed);
    return false;
  }
  gfx::render_worker::gc2pc_fg_pump_hook = [](bool idle) { pump(idle); };   /* only once frame generation was on */
  if (!g_gpu.dev) {
    if (!g_gpu.init(g_device, webgpu::g_graphicsConfig.surfaceConfiguration.format)) {
      g_gpu.failed = true;
      g_gpu.dev = nullptr;
      Log.warn("gc2pc frame generation: the shaders could not be created; frame generation is off");
      g_status.store(3, std::memory_order_relaxed);
      return false;
    }
    Log.info("gc2pc frame generation: ready");
  }
  const auto& src = webgpu::resample_present_source(encoder, viewport);
  if (src.size.width != g_gpu.w || src.size.height != g_gpu.h || src.format != g_gpu.fmt) {
    if (src.format != g_gpu.fmt) {   /* the surface format changed: new pipelines */
      g_gpu = gc2pc_fg_gpu::Gpu{};
      return false;
    }
    g_gpu.resize(src.size.width, src.size.height);
  }
  const bool had = g_gpu.push(encoder, src.texture);
  const double fps = 1000.0 / g_intervalMs;
  const float hz = g_refresh.load(std::memory_order_relaxed);
  const bool slow = g_intervalMs > 50.0;
  const bool room = hz < 1.f || hz >= fps * 1.85;
  const bool gen = had && !slow && room;
  g_status.store(gen ? 1 : 2, std::memory_order_relaxed);
  g_reason.store(gen ? 0 : !room ? 1 : slow ? 2 : 0, std::memory_order_relaxed);
  const bool repeat = g_repeat.load(std::memory_order_relaxed) != 0;
  if (gen && !repeat) g_gpu.synth(encoder);
  draw_to(encoder, view, gen && !repeat ? g_gpu.mid.v : g_gpu.frame[g_gpu.cur].v, viewport, ui);
  webgpu::gpu_prof::frame_end(encoder);
  const wgpu::CommandBufferDescriptor cd{.label = "Redraw command buffer"};
  const wgpu::CommandBuffer buf = encoder.Finish(&cd);
  g_queue.Submit(1, &buf);
  webgpu::gpu_prof::after_submit();
  const bool ok = present();
  if (ok) {
    if (gen) {
      g_nGen.fetch_add(1, std::memory_order_relaxed);
    } else {
      gfx::after_present();
      g_nReal.fetch_add(1, std::memory_order_relaxed);
    }
  }
  for (auto& cb : callbacks) {
    if (cb) cb();
  }
  if (now - g_logAt > std::chrono::seconds(10)) {
    if (g_logAt.time_since_epoch().count() != 0) {
      const unsigned r = g_nReal.load() - g_logReal, gn = g_nGen.load() - g_logGen;
      Log.info("gc2pc frame generation, last 10 s: {} game frames + {} in-between frames shown, {} real frames shown late, frame time {:.1f} ms, display {:.0f} Hz, {}x{}{}",
               r, gn, g_late, g_intervalMs, hz, g_gpu.w, g_gpu.h, gen ? "" : !room ? " (paused: display refresh below 1.85x the frame rate)" : slow ? " (paused: below 20 fps)" : "");
    }
    g_logAt = now;
    g_logReal = g_nReal.load();
    g_logGen = g_nGen.load();
    g_late = 0;
  }
  if (gen && ok) {
    g_pending = true;
    g_pendingUi = ui;
    g_pendingVp = viewport;
    g_due = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(g_intervalMs * 0.5));
  }
  return true;
}
} // namespace gc2pc_fg
#endif
