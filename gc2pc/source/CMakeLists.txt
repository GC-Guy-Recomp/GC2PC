cmake_minimum_required(VERSION 3.25)
project(gc2pc LANGUAGES C CXX)

# Output directory of tools/translate.py (contains funcs_*.c, func_table.c, modules.c, protos.h, ttyd.img, ...)
set(TTYD_GEN_DIR "" CACHE PATH "Directory produced by tools/translate.py")
if (NOT TTYD_GEN_DIR OR NOT EXISTS "${TTYD_GEN_DIR}/func_table.c")
  message(FATAL_ERROR "Set -DTTYD_GEN_DIR=<output of tools/translate.py> (run setup.ps1 first)")
endif ()

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif ()

# ---- Aurora: GX renderer (WebGPU/Dawn), SDL3 windowing and gamepad layer ----
include(FetchContent)
set(AURORA_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_DVD OFF CACHE BOOL "" FORCE)    # game files are read from the extracted folder by our own DVD layer
set(AURORA_ENABLE_CARD OFF CACHE BOOL "" FORCE)   # saves use our own memory-card layer
set(AURORA_ENABLE_THP ON CACHE BOOL "" FORCE)    # host THP movie decoder (runtime/gx/gx_wrap.cpp)
FetchContent_Declare(aurora
  GIT_REPOSITORY https://github.com/encounter/aurora.git
  GIT_TAG 51797212b9283e91cc03c273854d63b2421d8490)
FetchContent_MakeAvailable(aurora)

# Aurora's per-frame GPU staging buffers are sized for small GameCube homebrew-style scenes (5 MiB of vertices); Paper Mario's
# larger maps overflow them and the renderer aborts.  Enlarge them (patched in the fetched copy, idempotent).
set(_res_hpp "${aurora_SOURCE_DIR}/lib/gfx/resources.hpp")
file(READ "${_res_hpp}" _res)
set(_res_new "${_res}")
string(REGEX REPLACE "UniformBufferSize = [0-9]+;[^\n]*"  "UniformBufferSize = 100663296; // 96 MiB (ttyd)" _res_new "${_res_new}")
string(REGEX REPLACE "VertexBufferSize = [0-9]+;[^\n]*"   "VertexBufferSize = 67108864;   // 64 MiB (ttyd)" _res_new "${_res_new}")
string(REGEX REPLACE "IndexBufferSize = [0-9]+;[^\n]*"    "IndexBufferSize = 16777216;    // 16 MiB (ttyd)" _res_new "${_res_new}")
string(REGEX REPLACE "StorageBufferSize = [0-9]+;[^\n]*"  "StorageBufferSize = 100663296;  // 96 MiB (ttyd)" _res_new "${_res_new}")
if (NOT _res_new STREQUAL _res)
  file(WRITE "${_res_hpp}" "${_res_new}")
endif ()

# Aurora is fatal on GX logic ops other than CLEAR/COPY/NOOP; Paper Mario uses OR.  Approximate (OR -> additive, rest -> copy).
set(_gx_cpp "${aurora_SOURCE_DIR}/lib/gx/gx.cpp")
file(READ "${_gx_cpp}" _gx)
if (_gx MATCHES "DEFAULT_FATAL\\(\"unsupported logic op")
  string(REPLACE "DEFAULT_FATAL(\"unsupported logic op {}\", underlying(op));" "" _gx "${_gx}")
  string(REPLACE "    case GX_LO_CLEAR:\n" "    case GX_LO_OR:\n      colorBlendComponent = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::One};\n      break;\n    case GX_LO_CLEAR:\n" _gx "${_gx}")
  string(REPLACE "    case GX_LO_COPY:\n" "    default:\n    case GX_LO_COPY:\n" _gx "${_gx}")
  file(WRITE "${_gx_cpp}" "${_gx}")
endif ()

# T75: logic AND was drawn as COPY (the "rest -> copy" above).  Games mask the frame's alpha with it: Dave Mirra Freestyle BMX 2
# ANDs the alpha with 0x80 after drawing its shadow volumes, then darkens by that alpha; as COPY the alpha became 0x80 everywhere and
# the whole picture was darkened by half.  AND with a mask is approximated by MIN (exact for the usual masks on values that are 0 or
# have the mask's bits set), which leaves unshadowed pixels alone.  Applied to fresh and already patched Aurora sources alike.
file(READ "${_gx_cpp}" _gx3)
if (NOT _gx3 MATCHES "gc2pc_logic_and" AND _gx3 MATCHES "    default:\n    case GX_LO_COPY:\n")
  string(REPLACE "    default:\n    case GX_LO_COPY:\n" "    case GX_LO_AND: /* gc2pc_logic_and */\n      colorBlendComponent = {.operation = wgpu::BlendOperation::Min, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::One};\n      break;\n    default:\n    case GX_LO_COPY:\n" _gx3 "${_gx3}")
  file(WRITE "${_gx_cpp}" "${_gx3}")
endif ()
if (NOT _gx3 MATCHES "gc2pc_logic_and")
  message(WARNING "gc2pc: could not patch gx.cpp (logic AND)")
endif ()

# T63: a depth-test function outside the 8 the hardware has closed the game ("invalid depth fn", Metroid Prime).  Such a value
# cannot come from the 3-bit register, so the pipeline description was damaged; the draw is depth-tested with ALWAYS instead
# and the value reported.
file(READ "${_gx_cpp}" _gx2)
if (NOT _gx2 MATCHES "gc2pc_depthfn")
  string(REPLACE "    DEFAULT_FATAL(\"invalid depth fn {}\", underlying(func));"
                 "  default: { /* gc2pc_depthfn */\n    static unsigned ndf = 0;\n    if (ndf++ < 10) Log.error(\"invalid depth fn {}: drawn without a depth test\", underlying(func));\n    return wgpu::CompareFunction::Always;\n  }" _gx2 "${_gx2}")
  if (NOT _gx2 MATCHES "gc2pc_depthfn")
    message(WARNING "gc2pc: could not patch gx.cpp (invalid depth function)")
  else ()
    file(WRITE "${_gx_cpp}" "${_gx2}")
  endif ()
endif ()
# T99z8 gc2pc_samplersafe: an out-of-range wrap mode (3), texture filter (6, 7) or anisotropy value cannot come from a well-formed
# texture register, only from a command stream the renderer read out of step.  Aurora treated each as fatal, inside its FIFO
# processing thread: F-Zero GX's processing thread stopped in sampler / bind-group building after its loaded module began writing GPU
# commands itself (frame ~377), and the game then hung for good waiting for the frame to finish.  Such a draw now samples with
# repeat / linear / no anisotropy and the value is logged (first 10).  GC2PC_NO_SAMPLERSAFE=1 = fatal error, as before.
set(_ssafe_cpp "${aurora_SOURCE_DIR}/lib/gfx/texture.cpp")
file(READ "${_ssafe_cpp}" _ssafe)
if (NOT _ssafe MATCHES "gc2pc_samplersafe")
  string(REPLACE "#include <algorithm>\n" "#include <algorithm>\n#include <cstdlib> /* gc2pc_samplersafe */\n" _ssafe "${_ssafe}")
  string(REPLACE "    DEFAULT_FATAL(\"invalid wrap mode {}\", underlying(mode));"
                 "  default: { /* gc2pc_samplersafe */\n    if (std::getenv(\"GC2PC_NO_SAMPLERSAFE\")) FATAL(\"invalid wrap mode {}\", underlying(mode));\n    static unsigned nw = 0;\n    if (nw++ < 10) Log.error(\"invalid wrap mode {}: sampled with repeat\", underlying(mode));\n    return wgpu::AddressMode::Repeat;\n  }" _ssafe "${_ssafe}")
  string(REPLACE "    DEFAULT_FATAL(\"invalid filter mode {}\", static_cast<int>(filter));"
                 "  default: { /* gc2pc_samplersafe */\n    if (std::getenv(\"GC2PC_NO_SAMPLERSAFE\")) FATAL(\"invalid filter mode {}\", static_cast<int>(filter));\n    static unsigned nf = 0;\n    if (nf++ < 10) Log.error(\"invalid filter mode {}: sampled linear\", static_cast<int>(filter));\n    return {wgpu::FilterMode::Linear, wgpu::MipmapFilterMode::Undefined};\n  }" _ssafe "${_ssafe}")
  string(REPLACE "    DEFAULT_FATAL(\"invalid aniso {}\", static_cast<int>(aniso));"
                 "  default: { /* gc2pc_samplersafe */\n    if (std::getenv(\"GC2PC_NO_SAMPLERSAFE\")) FATAL(\"invalid aniso {}\", static_cast<int>(aniso));\n    static unsigned na = 0;\n    if (na++ < 10) Log.error(\"invalid aniso {}: none\", static_cast<int>(aniso));\n    return 1;\n  }" _ssafe "${_ssafe}")
  if (_ssafe MATCHES "DEFAULT_FATAL\\(\"invalid (wrap|filter|aniso)")
    message(WARNING "gc2pc: could not patch gfx/texture.cpp (sampler values)")
  else ()
    file(WRITE "${_ssafe_cpp}" "${_ssafe}")
  endif ()
endif ()
# A game that writes its GPU commands itself (Pokemon XD / Colosseum: the XF projection registers go straight into the stream, not
# through GXSetProjection) never passed the widescreen correction in gx_wrap.cpp: its 2D screens and 3D scenes were stretched over
# a 48:9 window.  Aurora's XF projection loader now asks gc2pc_raw_proj() to apply the same factor (GC2PC_NO_RAWPROJ=1: off).
set(_regs_cpp "${aurora_SOURCE_DIR}/lib/gx/regs.cpp")
file(READ "${_regs_cpp}" _regs)
if (NOT _regs MATCHES "gc2pc_raw_proj")
  string(REPLACE "void xf_load_projection(const u8* data) noexcept {\n  f32 p0 = read_bits<f32>(data + 0);\n  f32 p1 = read_bits<f32>(data + 4);\n  f32 p2 = read_bits<f32>(data + 8);\n  f32 p3 = read_bits<f32>(data + 12);\n  f32 p4 = read_bits<f32>(data + 16);\n  f32 p5 = read_bits<f32>(data + 20);\n  u32 projType = read_bits<u32>(data + 24);\n"
    "extern \"C\" void gc2pc_raw_proj(float* p, int type);\nvoid xf_load_projection(const u8* data) noexcept {\n  f32 p0 = read_bits<f32>(data + 0);\n  f32 p1 = read_bits<f32>(data + 4);\n  f32 p2 = read_bits<f32>(data + 8);\n  f32 p3 = read_bits<f32>(data + 12);\n  f32 p4 = read_bits<f32>(data + 16);\n  f32 p5 = read_bits<f32>(data + 20);\n  u32 projType = read_bits<u32>(data + 24);\n  { float pp[6] = {p0, p1, p2, p3, p4, p5}; gc2pc_raw_proj(pp, static_cast<int>(projType)); p0 = pp[0]; p1 = pp[1]; }\n" _regs "${_regs}")
  file(WRITE "${_regs_cpp}" "${_regs}")
endif ()

# A per-frame staging buffer overflow normally abort()s the whole game.  Report it and drop the offending draw instead.
set(_ib_hpp "${aurora_SOURCE_DIR}/lib/internal.hpp")
file(READ "${_ib_hpp}" _ib)
if (NOT _ib MATCHES "ttyd_capacity")
  string(REPLACE "  [[nodiscard]] bool empty() const noexcept { return m_length == 0; }" "  [[nodiscard]] bool empty() const noexcept { return m_length == 0; }\n  [[nodiscard]] size_t ttyd_capacity() const noexcept { return m_capacity; }\n  [[nodiscard]] bool ttyd_owned() const noexcept { return m_owned; }" _ib "${_ib}")
  file(WRITE "${_ib_hpp}" "${_ib}")
endif ()
set(_rec_cpp "${aurora_SOURCE_DIR}/lib/gfx/recording.cpp")
file(READ "${_rec_cpp}" _rec)
if (NOT _rec MATCHES "ttyd_overflow")
  string(REPLACE "Range push(ByteBuffer& target, const uint8_t* data, size_t length, size_t alignment) {\n" "Range push(ByteBuffer& target, const uint8_t* data, size_t length, size_t alignment) {\n  if (!target.ttyd_owned() && target.size() + length + alignment > target.ttyd_capacity()) { /* ttyd_overflow */\n    static unsigned n = 0; if (n++ < 20) fprintf(stderr, \"[aurora] staging buffer overflow: have %zu + need %zu (align %zu) > capacity %zu - draw dropped\\n\", target.size(), length, alignment, target.ttyd_capacity());\n    return {static_cast<uint32_t>(target.size()), 0};\n  }\n" _rec "${_rec}")
  file(WRITE "${_rec_cpp}" "#include <cstdio>\n${_rec}")
endif ()
file(READ "${_rec_cpp}" _rec)
if (NOT _rec MATCHES "gc2pc_stagefull")   # three quarters full: ask the runtime to finish the frame (gx_wrap.cpp gx_staging_relief)
  string(REPLACE "  if (!target.ttyd_owned() && target.size() + length + alignment > target.ttyd_capacity()) { /* ttyd_overflow */"
"  if (!target.ttyd_owned() && target.size() + length > target.ttyd_capacity() / 4 * 3) gc2pc_staging_full = 1; /* gc2pc_stagefull */\n  if (!target.ttyd_owned() && target.size() + length + alignment > target.ttyd_capacity()) { /* ttyd_overflow */" _rec "${_rec}")
  if (NOT _rec MATCHES "gc2pc_stagefull")
    message(WARNING "gc2pc: could not patch recording.cpp (staging nearly full)")
  else ()
    file(WRITE "${_rec_cpp}" "extern \"C\" volatile int gc2pc_staging_full;\n${_rec}")
  endif ()
endif ()



# EFB-copy textures are scaled with the render target; a large copy x a large render_scale can exceed the GPU texture limit (fatal).
set(_fb_cpp "${aurora_SOURCE_DIR}/lib/dolphin/gx/GXFrameBuffer.cpp")
file(READ "${_fb_cpp}" _fb)
if (NOT _fb MATCHES "ttyd_clampcopy")
  string(REPLACE "  return {scaledWidth, scaledHeight};\n" "  u32 cw = scaledWidth, ch = scaledHeight; /* ttyd_clampcopy */\n  const u32 lim = 8192;\n  if (cw > lim || ch > lim) { const float k = static_cast<float>(lim) / static_cast<float>(std::max(cw, ch)); cw = std::max<u32>(static_cast<u32>(cw * k), 1); ch = std::max<u32>(static_cast<u32>(ch * k), 1); }\n  return {cw, ch};\n" _fb "${_fb}")
  file(WRITE "${_fb_cpp}" "${_fb}")
endif ()

# 4:3 setting: the picture is fitted to the TV's 4:3, not to the EFB's own shape.  Games with a half-height EFB (640x224,
# shown line-doubled to 448 by the VI, e.g. Dragon Ball Z Budokai) were otherwise letterboxed to 640:224 and looked stretched wide.
set(_win_cpp "${aurora_SOURCE_DIR}/lib/window.cpp")
file(READ "${_win_cpp}" _win)
if (NOT _win MATCHES "ttyd_tv43")
  string(REPLACE "fit_frame_buffer_to_aspect(fb_w, fb_h, static_cast<float>(baseW) / static_cast<float>(baseH));" "fit_frame_buffer_to_aspect(fb_w, fb_h, 4.f / 3.f); /* ttyd_tv43 */" _win "${_win}")
  file(WRITE "${_win_cpp}" "${_win}")
endif ()

# Aspect-ratio setting (F1 menu: 4:3 / 16:9 / 21:9 / 48:9): the picture is fitted into the window at the chosen shape instead of the
# fixed 4:3 above; platform_aurora.cpp sets it with gc2pc_set_fit_aspect().
file(READ "${_win_cpp}" _win)
if (_win MATCHES "ttyd_tv43" AND NOT _win MATCHES "gc2pc_fitaspect")
  string(REPLACE "fit_frame_buffer_to_aspect(fb_w, fb_h, 4.f / 3.f); /* ttyd_tv43 */" "fit_frame_buffer_to_aspect(fb_w, fb_h, g_gc2pcFitAspect); /* ttyd_tv43 gc2pc_fitaspect */" _win "${_win}")
  string(REPLACE "bool g_frameBufferAspectFit = false;\n" "bool g_frameBufferAspectFit = false;\nfloat g_gc2pcFitAspect = 4.f / 3.f; /* gc2pc_fitaspect */\n" _win "${_win}")
  string(REPLACE "void set_frame_buffer_aspect_fit(bool fit) {" "void gc2pc_set_fit_aspect(float a) {\n  if (a < 0.1f) {\n    a = 4.f / 3.f;\n  }\n  if (g_gc2pcFitAspect == a) {\n    return;\n  }\n  g_gc2pcFitAspect = a;\n  request_frame_buffer_resize();\n}\n\nvoid set_frame_buffer_aspect_fit(bool fit) {" _win "${_win}")
  file(WRITE "${_win_cpp}" "${_win}\nextern \"C\" void gc2pc_set_fit_aspect(float a) { aurora::window::gc2pc_set_fit_aspect(a); }\n")
endif ()

# T99z89 gc2pc_drawbatch: Aurora woke its command-processing thread after every single draw (kDrawBatchSize = 1).  A game that
# draws ~1400 small meshes a frame (Crash Bandicoot: The Wrath of Cortex) paid one thread wake-up (a system call, and the
# worker going to sleep again) per draw on the game thread.  Draws are now handed over 16 at a time; every sync point (frame
# end, copies, draw-done, display lists, drain) still hands over everything at once.  GC2PC_NO_DRAWBATCH=1: one at a time.
set(_fifo_cpp "${aurora_SOURCE_DIR}/lib/gx/fifo.cpp")
file(READ "${_fifo_cpp}" _fifo)
if (NOT _fifo MATCHES "gc2pc_drawbatch")
  string(REPLACE "constexpr uint32_t kDrawBatchSize = 1;"
                 "static const uint32_t kDrawBatchSize = [] { const char* e = std::getenv(\"GC2PC_NO_DRAWBATCH\"); return (e && *e == '1') ? 1u : 16u; }(); /* gc2pc_drawbatch */" _fifo "${_fifo}")
  string(REPLACE "#include <cstring>\n" "#include <cstring>\n#include <cstdlib>\n" _fifo "${_fifo}")
  if (NOT _fifo MATCHES "gc2pc_drawbatch")
    message(WARNING "gc2pc: could not patch fifo.cpp (draw batching)")
  endif ()
  file(WRITE "${_fifo_cpp}" "${_fifo}")
endif ()

# A texture coordinate generated from a lit color (GX_TG_COLOR0/1) needs that color channel in the vertex shader even when
# no TEV stage samples the channel; otherwise the shader references an undeclared output and Aurora aborts (Mario Strikers).
set(_si_cpp "${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp")
file(READ "${_si_cpp}" _si)
if (NOT _si MATCHES "gc2pc_tgcolor")
  string(REPLACE "    if (tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7) {\n      info.sampledTexCoords.set(tcg.embossSrc);"
                 "    if (tcg.src == GX_TG_COLOR0) info.sampledColorChannels.set(0); /* gc2pc_tgcolor */\n    if (tcg.src == GX_TG_COLOR1) info.sampledColorChannels.set(1);\n    if (tcg.type >= GX_TG_BUMP0 && tcg.type <= GX_TG_BUMP7) {\n      info.sampledTexCoords.set(tcg.embossSrc);" _si "${_si}")
  if (NOT _si MATCHES "gc2pc_tgcolor")
    message(WARNING "gc2pc: could not patch shader_info.cpp (texgen from color)")
  endif ()
  file(WRITE "${_si_cpp}" "${_si}")
endif ()

# Upload only the part of each indexed vertex array a draw actually references (full uploads exhaust the storage buffer).
set(_cp_cpp "${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp")
file(READ "${_cp_cpp}" _cp)
if (NOT _cp MATCHES "ttyd_scan_indices")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/array_scan.inc" _scan)
  string(REPLACE "static void push_gx_draw(GXPrimitive prim," "${_scan}\nstatic void push_gx_draw(GXPrimitive prim," _cp "${_cp}")
  string(REPLACE "    if (array.cachedRange.size == 0) {\n      array.cachedRange = gfx::push_storage(static_cast<const uint8_t*>(array.data), array.size);"
                 "    if (array.cachedRange.size < sTtydNeed[i] || array.cachedRange.size == 0) {\n      array.cachedRange = gfx::push_storage(static_cast<const uint8_t*>(array.data), sTtydNeed[i] ? sTtydNeed[i] : array.size);" _cp "${_cp}")
  string(REPLACE "  const bool cleanState = g_gxState.dirty == 0 && fmt == sDrawCache.lastDrawFmt"
                 "  const auto vertexData = reader.take(totalVtxBytes);\n  ttyd_scan_indices(vertexData.data(), vtxCount, vtxSize);\n  const bool cleanState = g_gxState.dirty == 0 && ttyd_arrays_cover() && fmt == sDrawCache.lastDrawFmt" _cp "${_cp}")
  string(REPLACE "  const auto vertexData = reader.take(totalVtxBytes);\n  gfx::Range vertRange = gfx::push_verts(" "  gfx::Range vertRange = gfx::push_verts(" _cp "${_cp}")
  string(REPLACE "    const auto vertexData = reader.take(totalVtxBytes);\n    const gfx::Range vertRange = gfx::push_verts(" "    const auto vertexData = reader.take(totalVtxBytes);\n    ttyd_scan_indices(vertexData.data(), vtxCount, vtxSize);\n    const gfx::Range vertRange = gfx::push_verts(" _cp "${_cp}")
  file(WRITE "${_cp_cpp}" "${_cp}")
endif ()

# T99e gc2pc_arrcache: one upload per indexed vertex array (guest address) per renderer frame (runtime/patches/array_cache.inc).
# Separate idempotent step so already-fetched (already ttyd_scan-patched) Aurora copies get it too.
file(READ "${_cp_cpp}" _cp)
if (NOT _cp MATCHES "gc2pc_arrcache")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/array_cache.inc" _ac)
  string(REPLACE "#include \"../gfx/recording.hpp\"" "#include \"../gfx/recording.hpp\"\n#include \"../gfx/frame.hpp\"\n#include <cstdlib>\n#include <unordered_map>" _cp "${_cp}")
  string(REPLACE "static void handle_draw(u8 cmd, ByteReader& reader) noexcept;" "static void handle_draw(u8 cmd, ByteReader& reader) noexcept;\nstatic void gc2pc_arrcache_clear() noexcept;" _cp "${_cp}")
  string(REPLACE "static void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount," "${_ac}\nstatic void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount," _cp "${_cp}")
  string(REPLACE "array.cachedRange = gfx::push_storage(static_cast<const uint8_t*>(array.data), sTtydNeed[i] ? sTtydNeed[i] : array.size);"
                 "array.cachedRange = gc2pc_arrcache_push(array.data, sTtydNeed[i] ? sTtydNeed[i] : array.size);" _cp "${_cp}")
  string(REPLACE "    case CP_CMD_INVAL_VTX: {\n      for (auto& array : g_gxState.arrays) {"
                 "    case CP_CMD_INVAL_VTX: {\n      gc2pc_arrcache_clear();\n      for (auto& array : g_gxState.arrays) {" _cp "${_cp}")
  if (NOT _cp MATCHES "gc2pc_arrcache_push\\(array" OR NOT _cp MATCHES "gc2pc_arrcache_clear\\(\\);\n      for")
    message(WARNING "gc2pc: could not patch command_processor.cpp (array upload cache)")
  endif ()
  file(WRITE "${_cp_cpp}" "${_cp}")
endif ()

# T99h-undo: the vertex-array span upload (gc2pc_arrspan, Test 110) crashed Tak at its main menu.  It is taken out again here from an
# Aurora copy that already got it (runtime/patches/array_span.inc is kept only so its text can be removed).
file(READ "${_cp_cpp}" _cp)
if (_cp MATCHES "gc2pc_arrspan")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/array_span.inc" _asp)
  string(REPLACE "\nstatic bool gc2pc_span_covers(int i, const gfx::Range& r, u32 need) noexcept; /* gc2pc_arrspan */\nstatic u32 gc2pc_span_lo(int i, const gfx::Range& r) noexcept;\nstatic void gc2pc_span_clear() noexcept;" "" _cp "${_cp}")
  string(REPLACE "${_asp}\nstatic void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount," "static void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount," _cp "${_cp}")
  string(REPLACE "\n  gc2pc_span_scan(vertexData.data(), vtxCount, vtxSize);" "" _cp "${_cp}")
  string(REPLACE "    if (!gc2pc_span_covers(i, array.cachedRange, sTtydNeed[i])) { /* gc2pc_arrspan */\n      array.cachedRange = gc2pc_span_push(i, array.data, sTtydNeed[i], array.size);"
                 "    if (array.cachedRange.size < sTtydNeed[i] || array.cachedRange.size == 0) {\n      array.cachedRange = gc2pc_arrcache_push(array.data, sTtydNeed[i] ? sTtydNeed[i] : array.size);" _cp "${_cp}")
  string(REPLACE "    immediates.arrayStart[i - GX_VA_POS] = array.cachedRange.offset - gc2pc_span_lo(i, array.cachedRange); /* gc2pc_arrspan: wraps in the shader's u32 sum */"
                 "    immediates.arrayStart[i - GX_VA_POS] = array.cachedRange.offset;" _cp "${_cp}")
  string(REPLACE "    if (sTtydNeed[i] != 0 && !gc2pc_span_covers(i, g_gxState.arrays[i].cachedRange, sTtydNeed[i])) return false; /* gc2pc_arrspan */"
                 "    if (sTtydNeed[i] > g_gxState.arrays[i].cachedRange.size) return false;" _cp "${_cp}")
  string(REPLACE "ttyd_inval_check(i, static_cast<const uint8_t*>(array.data) + gc2pc_span_lo(i, array.cachedRange), array.cachedRange);" "ttyd_inval_check(i, array.data, array.cachedRange);" _cp "${_cp}")
  string(REPLACE "ttyd_inval_note(i, static_cast<const uint8_t*>(array.data) + gc2pc_span_lo(i, array.cachedRange), array.cachedRange);" "ttyd_inval_note(i, array.data, array.cachedRange);" _cp "${_cp}")
  string(REPLACE "XXH3_64bits(data, r.size) != sTtydInvHash[i]) { r = {}; gc2pc_arrcache_clear(); gc2pc_span_clear(); }" "XXH3_64bits(data, r.size) != sTtydInvHash[i]) r = {};" _cp "${_cp}")
  if (_cp MATCHES "gc2pc_span|gc2pc_arrspan")
    message(WARNING "gc2pc: could not fully remove the vertex array span patch from command_processor.cpp: delete the build folder's aurora-src so it is fetched again")
  endif ()
  file(WRITE "${_cp_cpp}" "${_cp}")
endif ()

# GX bounding box (GXClearBoundingBox/GXReadBoundingBox): computed per draw from the transformed vertex positions
# (runtime/patches/bbox.inc).  Separate idempotent step so already-fetched Aurora copies get it too.
file(READ "${_cp_cpp}" _cp)
if (NOT _cp MATCHES "gc2pc_bbox_clear")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/bbox.inc" _bbox)
  string(REPLACE "static void push_gx_draw(GXPrimitive prim," "${_bbox}\nstatic void push_gx_draw(GXPrimitive prim," _cp "${_cp}")
  string(REPLACE "ttyd_scan_indices(vertexData.data(), vtxCount, vtxSize);" "ttyd_scan_indices(vertexData.data(), vtxCount, vtxSize);\n  ttyd_bbox_draw(vertexData.data(), vtxCount, vtxSize);" _cp "${_cp}")
  file(WRITE "${_cp_cpp}" "#include <cstring>\n${_cp}")
endif ()

# Alpha-aware bounding box (runtime/patches/bbox_alpha.inc): pixels the alpha test rejects do not count, as on the
# console.  Own marker, so Aurora copies already carrying the vertex box get it too.
file(READ "${_cp_cpp}" _cp)
if (NOT _cp MATCHES "gc2pc_bboxalpha")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/bbox_alpha.inc" _bba)
  string(REPLACE "static void push_gx_draw(GXPrimitive prim," "${_bba}\nstatic void push_gx_draw(GXPrimitive prim," _cp "${_cp}")
  string(REPLACE "ttyd_bbox_draw(vertexData.data(), vtxCount, vtxSize);" "if (!gc2pc_bbox_alpha(vertexData.data(), vtxCount, vtxSize, prim)) ttyd_bbox_draw(vertexData.data(), vtxCount, vtxSize);" _cp "${_cp}")
  if (NOT _cp MATCHES "gc2pc_bboxalpha")
    message(WARNING "gc2pc: could not patch command_processor.cpp (alpha bounding box)")
  endif ()
  file(WRITE "${_cp_cpp}" "${_cp}")
endif ()

# T96 (trial): GXInvalidateVtxCache keeps the vertex arrays already uploaded this frame when their bytes have not changed
# (runtime/patches/inval_hash.inc; Tiger Woods PGA Tour 2005 overflowed the upload buffer).  Own marker.  GC2PC_NO_INVALHASH=1 at run time = old.
file(READ "${_cp_cpp}" _cp)
if (NOT _cp MATCHES "gc2pc_invalhash")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/inval_hash.inc" _ivh)
  string(REPLACE "#include \"command_processor.hpp\"" "#include <xxhash.h>\n#include <cstdlib>\n#include \"command_processor.hpp\"" _cp "${_cp}")
  string(REPLACE "ProcessResult process(const u8* data, u32 size) noexcept {" "${_ivh}\nProcessResult process(const u8* data, u32 size) noexcept {" _cp "${_cp}")
  string(REPLACE "    case CP_CMD_INVAL_VTX: {\n      for (auto& array : g_gxState.arrays) {\n        array.cachedRange = {};\n      }"
                 "    case CP_CMD_INVAL_VTX: {\n      if (ttyd_inval_hash_on()) { ttyd_inval_mark(); } else\n      for (auto& array : g_gxState.arrays) {\n        array.cachedRange = {};\n      }" _cp "${_cp}")
  string(REPLACE "    if (array.cachedRange.size < sTtydNeed[i] || array.cachedRange.size == 0) {\n      array.cachedRange = gfx::push_storage(static_cast<const uint8_t*>(array.data), sTtydNeed[i] ? sTtydNeed[i] : array.size);"
                 "    ttyd_inval_check(i, array.data, array.cachedRange);\n    if (array.cachedRange.size < sTtydNeed[i] || array.cachedRange.size == 0) {\n      array.cachedRange = gfx::push_storage(static_cast<const uint8_t*>(array.data), sTtydNeed[i] ? sTtydNeed[i] : array.size);\n      ttyd_inval_note(i, array.data, array.cachedRange);" _cp "${_cp}")
  if (NOT _cp MATCHES "ttyd_inval_mark\\(\\); } else" OR NOT _cp MATCHES "ttyd_inval_note\\(i,")
    message(WARNING "gc2pc: could not patch command_processor.cpp (vertex cache invalidate keeps unchanged arrays)")
  endif ()
  file(WRITE "${_cp_cpp}" "${_cp}")
endif ()

# T99i gc2pc_arrgrow: an indexed vertex array a frame keeps reading further into is uploaded in doubling steps
# (runtime/patches/array_grow.inc; Tak's one-triangle display lists re-uploaded a growing ~11 KB array start ~3,400 times a frame:
# upload buffer full, half-drawn frames shown).  Own marker; all four replacements or none.  GC2PC_NO_ARRGROW=1 at run time = T99e.
file(READ "${_cp_cpp}" _cp)
if (NOT _cp MATCHES "gc2pc_arrgrow")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/array_grow.inc" _agr)
  set(_cpg "${_cp}")
  string(REPLACE "#include \"command_processor.hpp\"" "#include <cstdio>\n#include \"command_processor.hpp\"" _cpg "${_cpg}")
  string(REPLACE "static bool sTtydInvVerify[GX_VA_MAX_ATTR];"
                 "static void gc2pc_arrcache_forget(const void* data) noexcept; /* gc2pc_arrgrow */\nstatic bool sTtydInvVerify[GX_VA_MAX_ATTR];" _cpg "${_cpg}")
  string(REPLACE "XXH3_64bits(data, r.size) != sTtydInvHash[i]) r = {};"
                 "XXH3_64bits(data, r.size) != sTtydInvHash[i]) { r = {}; gc2pc_arrcache_forget(data); } /* gc2pc_arrgrow */" _cpg "${_cpg}")
  string(REPLACE "static void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount,"
                 "${_agr}\nstatic void push_gx_draw(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount," _cpg "${_cpg}")
  string(REPLACE "array.cachedRange = gc2pc_arrcache_push(array.data, sTtydNeed[i] ? sTtydNeed[i] : array.size);"
                 "array.cachedRange = gc2pc_arrgrow_push(array.data, sTtydNeed[i] ? sTtydNeed[i] : array.size, array.size); /* gc2pc_arrgrow */" _cpg "${_cpg}")
  string(REGEX MATCHALL "/\\* gc2pc_arrgrow \\*/" _agn "${_cpg}")
  list(LENGTH _agn _agc)
  if (NOT _agc EQUAL 3 OR NOT _cpg MATCHES "static gfx::Range gc2pc_arrgrow_push")
    message(WARNING "gc2pc: could not patch command_processor.cpp (vertex array uploads in doubling steps): left unchanged")
  else ()
    file(WRITE "${_cp_cpp}" "${_cpg}")
  endif ()
endif ()

# T99z10 gc2pc_arrverify: after GXInvalidateVtxCache the per-frame array cache (gc2pc_arrcache) reuses an upload only if the array's
# bytes did not change (runtime/patches/array_verify.inc).  Works whichever order the earlier array patches were applied in.  Own marker;
# all four edits or none.  GC2PC_NO_ARRVERIFY=1 at run time = before.
file(READ "${_cp_cpp}" _cp)
if (NOT _cp MATCHES "gc2pc_arrverify")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/array_verify.inc" _avf)
  set(_cpv "${_cp}")
  if (NOT _cpv MATCHES "#include <xxhash.h>")
    string(REPLACE "#include \"command_processor.hpp\"" "#include <xxhash.h>\n#include \"command_processor.hpp\"" _cpv "${_cpv}")
  endif ()
  string(REPLACE "static void handle_draw(u8 cmd, ByteReader& reader) noexcept;"
                 "static void handle_draw(u8 cmd, ByteReader& reader) noexcept;\nstatic void gc2pc_arrverify_bump() noexcept; /* gc2pc_arrverify */" _cpv "${_cpv}")
  string(REPLACE "struct Gc2pcArrUp { gfx::Range range; size_t size; };" "${_avf}\nstruct Gc2pcArrUp { gfx::Range range; size_t size; };" _cpv "${_cpv}")
  string(REPLACE "  if (it != sGc2pcArrUps.end() && it->second.size >= size && it->second.range.size != 0) return it->second.range;\n  const gfx::Range r = gfx::push_storage(static_cast<const uint8_t*>(data), size);\n  sGc2pcArrUps[data] = Gc2pcArrUp{r, size};"
                 "  if (it != sGc2pcArrUps.end() && it->second.size >= size && it->second.range.size != 0 && gc2pc_arrverify_same(data)) return it->second.range;\n  const gfx::Range r = gfx::push_storage(static_cast<const uint8_t*>(data), size);\n  sGc2pcArrUps[data] = Gc2pcArrUp{r, size};\n  gc2pc_arrverify_note(data, size); /* gc2pc_arrverify */" _cpv "${_cpv}")
  string(REPLACE "    case CP_CMD_INVAL_VTX: {\n" "    case CP_CMD_INVAL_VTX: {\n      gc2pc_arrverify_bump(); /* gc2pc_arrverify */\n" _cpv "${_cpv}")
  string(REGEX MATCHALL "/\\* gc2pc_arrverify \\*/" _avn "${_cpv}")
  list(LENGTH _avn _avc)
  if (NOT _avc EQUAL 3 OR NOT _cpv MATCHES "struct Gc2pcArrSig")
    message(WARNING "gc2pc: could not patch command_processor.cpp (array cache check after invalidate): left unchanged")
  else ()
    file(WRITE "${_cp_cpp}" "${_cpv}")
  endif ()
endif ()

# T96 (trial): while the game thread waits in aurora_begin_frame (GPU busy, e.g. new pipelines), the game's audio interrupt keeps
# running (runtime/hle/thread.c gc2pc_render_wait_hook; NFL Blitz 2003's 1-2 s waits broke its sound).  Own marker.  GC2PC_NO_WAITAUDIO=1 at run time = old.
set(_frm_cpp "${aurora_SOURCE_DIR}/lib/gfx/frame.cpp")
file(READ "${_frm_cpp}" _frm)
if (NOT _frm MATCHES "gc2pc_waitaudio")
  string(REPLACE "void wait_for_gpu_progress(std::chrono::nanoseconds sleepDuration) {\n"
                 "extern \"C\" void gc2pc_render_wait_hook(void); /* gc2pc_waitaudio */\nvoid wait_for_gpu_progress(std::chrono::nanoseconds sleepDuration) {\n  gc2pc_render_wait_hook();\n" _frm "${_frm}")
  if (NOT _frm MATCHES "gc2pc_waitaudio")
    message(WARNING "gc2pc: could not patch frame.cpp (audio during renderer waits)")
  endif ()
  file(WRITE "${_frm_cpp}" "${_frm}")
endif ()

# Texture cache statistics in the log every 300 frames (diagnostics: uploads, hashing and cache sizes per frame), to
# find what fills video memory (Super Mario Strikers ran out of it at match start).  Own marker.
set(_txc_cpp "${aurora_SOURCE_DIR}/lib/gx/texture.cpp")
file(READ "${_txc_cpp}" _txc)
if (NOT _txc MATCHES "gc2pc_texstats")
  string(REPLACE "  s_stats = {};\n  s_stats.pendingLoads = streamingStats.pendingLoads;"
                 "  if (s_frameCount % 300 == 0) /* gc2pc_texstats */\n    fprintf(stderr, \"[texstats] frame %llu: upload %llu KB, hashed %llu KB, misses %llu, content cache %llu MB / %llu, copy cache %llu MB / %llu, objects %zu, evictions %llu\\n\", (unsigned long long)s_frameCount, (unsigned long long)(s_stats.uploadBytes >> 10), (unsigned long long)(s_stats.hashedBytes >> 10), (unsigned long long)s_stats.misses, (unsigned long long)(s_stats.contentCacheBytes >> 20), (unsigned long long)s_stats.contentCacheEntries, (unsigned long long)(s_stats.copyCacheBytes >> 20), (unsigned long long)s_stats.copyCacheEntries, (size_t)s_textureObjectCaches.size(), (unsigned long long)s_stats.evictions);\n  s_stats = {};\n  s_stats.pendingLoads = streamingStats.pendingLoads;" _txc "${_txc}")
  if (NOT _txc MATCHES "gc2pc_texstats")
    message(WARNING "gc2pc: could not patch texture.cpp (stats)")
  else ()
    file(WRITE "${_txc_cpp}" "#include <cstdio>\n${_txc}")
  endif ()
endif ()

# Video-memory guard + texture statistics summed over 300 frames (runtime/patches/vram_guard.inc), every live GPU texture
# counted (TextureRef in gfx/texture.hpp), and a larger content cache (128 -> 768 MB: texture packs churned through
# 128 MB, re-hashing and re-uploading big replacements; the guard bounds the total anyway).  Own markers.
file(READ "${_txc_cpp}" _txc)
if (NOT _txc MATCHES "gc2pc_vramguard")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/vram_guard.inc" _vg)
  string(REPLACE "void end_frame() noexcept {\n  const auto streamingStats" "${_vg}\nvoid end_frame() noexcept {\n  const auto streamingStats" _txc "${_txc}")
  string(REPLACE "  s_stats = {};\n  s_stats.pendingLoads = streamingStats.pendingLoads;" "  gc2pc_frame_stats(); /* gc2pc_vramguard */\n  s_stats = {};\n  s_stats.pendingLoads = streamingStats.pendingLoads;" _txc "${_txc}")
  string(REPLACE "  if (s_frameCount % 300 == 0) /* gc2pc_texstats */" "  if (false) /* gc2pc_texstats (replaced by gc2pc_frame_stats) */" _txc "${_txc}")
  if (NOT _txc MATCHES "gc2pc_frame_stats\\(\\); /\\* gc2pc_vramguard")
    message(WARNING "gc2pc: could not patch texture.cpp (video-memory guard)")
  else ()
    file(WRITE "${_txc_cpp}" "#include <atomic>\n#include <cstdlib>\n${_txc}")
  endif ()
endif ()
set(_gtx_hpp "${aurora_SOURCE_DIR}/lib/gfx/texture.hpp")
file(READ "${_gtx_hpp}" _gtx)
if (NOT _gtx MATCHES "gc2pc_live_tex")
  string(REPLACE "struct TextureRef {\n" "inline std::atomic<int64_t> gc2pc_live_tex_bytes{0}; /* gc2pc_live_tex */\ninline std::atomic<int64_t> gc2pc_live_tex_count{0};\nstruct TextureRef {\n  int64_t gc2pcBytes = 0;\n  ~TextureRef() { gc2pc_live_tex_bytes -= gc2pcBytes; --gc2pc_live_tex_count; }\n" _gtx "${_gtx}")
  string(REPLACE "  , gxFormat(gxFormat) {}\n};" "  , gxFormat(gxFormat) {\n    gc2pcBytes = (int64_t)size.width * size.height * (size.depthOrArrayLayers ? size.depthOrArrayLayers : 1) * 4 * (mipCount > 1 ? 4 : 3) / 3;\n    gc2pc_live_tex_bytes += gc2pcBytes; ++gc2pc_live_tex_count;\n  }\n};" _gtx "${_gtx}")
  if (NOT _gtx MATCHES "gc2pc_live_tex_bytes \\+= gc2pcBytes")
    message(WARNING "gc2pc: could not patch gfx/texture.hpp (live texture count)")
  else ()
    file(WRITE "${_gtx_hpp}" "#include <atomic>\n#include <cstdint>\n${_gtx}")
  endif ()
endif ()
# A GPU out-of-memory error aborted the game.  Now the texture caches are released (vram_guard.inc) and the game goes on;
# errors about the invalid objects that failed allocation left behind are logged, not fatal, for the next 10 seconds.
set(_gpu_cpp "${aurora_SOURCE_DIR}/lib/webgpu/gpu.cpp")
file(READ "${_gpu_cpp}" _gpu)
if (NOT _gpu MATCHES "gc2pc_oom")
  string(REPLACE "          if (g_initialized) {\n            FATAL(\"WebGPU error {}: {}\", underlying(type), message);"
"          static std::atomic<uint64_t> gc2pcOomAt{0}; /* gc2pc_oom */\n          static std::atomic<unsigned> gc2pcOomLogs{0};\n          const uint64_t gc2pcNow = SDL_GetTicks();\n          if (g_initialized && (type == wgpu::ErrorType::OutOfMemory || (gc2pcOomAt.load() != 0 && gc2pcNow - gc2pcOomAt.load() < 10000))) {\n            if (type == wgpu::ErrorType::OutOfMemory) { gc2pcOomAt = gc2pcNow ? gc2pcNow : 1; ::aurora::gx::texture::gc2pc_request_vram_purge(2); }\n            if (gc2pcOomLogs++ < 40) Log.warn(\"WebGPU error {} (recovering: video memory released): {}\", underlying(type), message);\n          } else if (g_initialized) {\n            FATAL(\"WebGPU error {}: {}\", underlying(type), message);" _gpu "${_gpu}")
  if (NOT _gpu MATCHES "gc2pc_oom")
    message(WARNING "gc2pc: could not patch gpu.cpp (out-of-memory recovery)")
  else ()
    file(WRITE "${_gpu_cpp}" "#include <SDL3/SDL_timer.h>\nnamespace aurora::gx::texture { void gc2pc_request_vram_purge(int why) noexcept; }\n${_gpu}")
  endif ()
endif ()
# Depth EFB copies from a multisampled EFB (MSAA on) aborted the game (Mario Kart Double Dash at race start).  Skipped
# with a warning: that copy's texture stays empty, the game runs.
set(_enc_cpp "${aurora_SOURCE_DIR}/lib/gfx/encoding.cpp")
file(READ "${_enc_cpp}" _enc)
if (NOT _enc MATCHES "gc2pc_depthms")
  string(REPLACE "    if (isDepth && passInfo.msaaSamples > 1) {\n      Log.fatal(\"Depth tex copies from multisampled EFB targets are not supported\");\n    }"
"    const bool gc2pcSkipDepthMs = isDepth && passInfo.msaaSamples > 1; /* gc2pc_depthms */\n    if (gc2pcSkipDepthMs) {\n      static bool gc2pcWarned = false;\n      if (!gc2pcWarned) { gc2pcWarned = true; Log.warn(\"depth texture copy from a multisampled EFB skipped (MSAA on); anti-aliasing is turned off for the next start\"); gc2pc_msaa_depth_copy(); }\n    }" _enc "${_enc}")
  string(REPLACE "    if (needsConversion) {\n      tex_copy_conv::run(cmd, convReq);" "    if (gc2pcSkipDepthMs) {\n    } else if (needsConversion) {\n      tex_copy_conv::run(cmd, convReq);" _enc "${_enc}")
  if (NOT _enc MATCHES "else if \\(needsConversion\\)")
    message(WARNING "gc2pc: could not patch encoding.cpp (MSAA depth copy)")
  else ()
    file(WRITE "${_enc_cpp}" "extern \"C\" void gc2pc_msaa_depth_copy(void);\n${_enc}")
  endif ()
endif ()
file(READ "${_enc_cpp}" _enc)
if (_enc MATCHES "gc2pc_depthms" AND NOT _enc MATCHES "gc2pc_msaa_depth_copy")   # upgrade: also switch MSAA off for the next start
  string(REPLACE "Log.warn(\"depth texture copy from a multisampled EFB skipped (MSAA on); that effect will be missing\"); }" "Log.warn(\"depth texture copy from a multisampled EFB skipped (MSAA on); anti-aliasing is turned off for the next start\"); gc2pc_msaa_depth_copy(); }" _enc "${_enc}")
  file(WRITE "${_enc_cpp}" "extern \"C\" void gc2pc_msaa_depth_copy(void);\n${_enc}")
endif ()
# Multi-pass surfaces (a ground drawn twice, the second pass with depth test EQUAL) showed black bands that moved with
# the camera (Dragon Ball Z's ground): the two passes come from different shaders whose positions may differ in the last
# bit.  Positions are now @invariant (computed identically in every shader) and EQUAL is tested as LEQUAL.
set(_sh2_cpp "${aurora_SOURCE_DIR}/lib/gx/shader.cpp")
file(READ "${_sh2_cpp}" _sh2)
if (NOT _sh2 MATCHES "gc2pc_invariant")
  string(REPLACE "    @builtin(position) pos: vec4f,{2}" "    @builtin(position) @invariant pos: vec4f,{2} // gc2pc_invariant" _sh2 "${_sh2}")
  if (NOT _sh2 MATCHES "gc2pc_invariant")
    message(WARNING "gc2pc: could not patch shader.cpp (invariant position)")
  else ()
    file(WRITE "${_sh2_cpp}" "${_sh2}")
  endif ()
endif ()
# A vertex without a color while a color channel reads the vertex color: the console (and Dolphin) use white, and
# color 1 stands in for a missing color 0.  The renderer used black, so lit or vertex-colored models without vertex
# colors drew solid black (Pokemon Colosseum / Kirby Air Ride characters, HAL's sysdolphin models).
file(READ "${_sh2_cpp}" _sh3)
if (NOT _sh3 MATCHES "gc2pc_missingclr")
  string(REPLACE "    if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) {\n      return \"vec4f(0.0, 0.0, 0.0, 0.0)\"s;"
"    if (attr == GX_VA_CLR0 || attr == GX_VA_CLR1) { /* gc2pc_missingclr */\n      if (attr == GX_VA_CLR0 && config.attrs[GX_VA_CLR1].attrType != GX_NONE) return \"in_clr1\"s;\n      return \"vec4f(1.0, 1.0, 1.0, 1.0)\"s;" _sh3 "${_sh3}")
  if (NOT _sh3 MATCHES "gc2pc_missingclr")
    message(WARNING "gc2pc: could not patch shader.cpp (missing vertex color)")
  else ()
    file(WRITE "${_sh2_cpp}" "${_sh3}")
  endif ()
endif ()
# T63: a frame starts from the previous frame's picture (and/or depth) when the game's last display copy did not clear it
# (GXCopyDisp without clear, or with colour / depth updates off), as on the console; runtime/gx/gx_wrap.cpp sets
# gc2pc_efb_keep.  Games that keep their picture between frames flashed black on frames that draw nothing.
file(READ "${_rec_cpp}" _rec5)
if (NOT _rec5 MATCHES "gc2pc_efbkeep")
  string(REPLACE "  pass.clearDepthValue = gx::clear_depth_value();\n  g_recorder.currentRenderPass = 0;"
                 "  pass.clearDepthValue = gx::clear_depth_value();\n  if (gc2pc_efb_keep & 1) pass.colorAttachments[SceneColorAttachmentIndex].clear = false; /* gc2pc_efbkeep */\n  if (gc2pc_efb_keep & 2) pass.clearDepth = false;\n  gc2pc_efb_keep = 0;\n  g_recorder.currentRenderPass = 0;" _rec5 "${_rec5}")
  if (NOT _rec5 MATCHES "gc2pc_efbkeep")
    message(WARNING "gc2pc: could not patch recording.cpp (keep the picture between frames)")
  else ()
    file(WRITE "${_rec_cpp}" "extern \"C\" int gc2pc_efb_keep;\n${_rec5}")
  endif ()
endif ()
# T64: when a frame keeps the previous picture (above), the parts of a widescreen picture outside the game's own 4:3 area are
# cleared: the game only redraws (and clears) its 4:3 area, so at 48:9 the side screens kept old menus for good (Backyard
# Baseball 2007, which copies without clearing and redraws its whole 4:3 picture every frame).  g_gx_xscale (gx_wrap.cpp)
# is the 4:3 share of the picture width.
file(READ "${_rec_cpp}" _rec6)
if (NOT _rec6 MATCHES "gc2pc_efbsides")
  string(REPLACE "  if (gc2pc_efb_keep & 2) pass.clearDepth = false;\n  gc2pc_efb_keep = 0;\n"
                 "  if (gc2pc_efb_keep & 2) pass.clearDepth = false;\n  const int gc2pc_keep_now = gc2pc_efb_keep; /* gc2pc_efbsides */\n  gc2pc_efb_keep = 0;\n" _rec6 "${_rec6}")
  string(REPLACE "  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});\n  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});\n}\n\nRecordedFrame end_recording() {"
                 "  if (gc2pc_keep_now) gc2pc_clear_sides(); /* gc2pc_efbsides */\n  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_recorder.cachedViewport});\n  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_recorder.cachedScissor});\n}\n\nRecordedFrame end_recording() {" _rec6 "${_rec6}")
  string(REGEX MATCHALL "gc2pc_efbsides" _es "${_rec6}")
  list(LENGTH _es _esn)
  if (NOT _esn EQUAL 2)
    message(WARNING "gc2pc: could not patch recording.cpp (clear the sides of a kept picture)")
  else ()
    file(WRITE "${_rec_cpp}" "extern \"C\" float g_gx_xscale;\nnamespace aurora::gfx { void gc2pc_clear_sides(); }\n${_rec6}\nnamespace aurora::gfx {\n/* gc2pc_efbsides: clear the picture (colour and depth) outside the game's 4:3 area */\nvoid gc2pc_clear_sides() {\n  const float f = g_gx_xscale;\n  if (!(f > 0.05f && f < 0.999f)) return;\n  const auto W = static_cast<int32_t>(webgpu::g_frameBuffer.size.width), H = static_cast<int32_t>(webgpu::g_frameBuffer.size.height);\n  const int32_t cw = static_cast<int32_t>(static_cast<float>(W) * f), x0 = (W - cw) / 2, x1 = x0 + cw;\n  const auto& c = gx::g_gxState.clearColor;\n  for (int s = 0; s < 2; ++s) {\n    const ClipRect r = s == 0 ? ClipRect{0, 0, x0, H} : ClipRect{x1, 0, W - x1, H};\n    if (r.width <= 0 || r.height <= 0) continue;\n    push_draw_command(clear::DrawData{\n        .pipeline = pipeline_ref(clear::PipelineConfig{.clearColor = true, .clearAlpha = true, .clearDepth = true}),\n        .color = wgpu::Color{.r = c.x(), .g = c.y(), .b = c.z(), .a = c.w()},\n        .depth = gx::clear_depth_value(),\n        .rect = r,\n    });\n  }\n}\n} // namespace aurora::gfx\n")
  endif ()
endif ()
# T99i gc2pc_sideskeep: bit 4 of gc2pc_efb_keep = the kept picture's wide sides are current (the frame drew across them, or drew
# nothing, or it was finished early for the upload buffer): they are not cleared (runtime/gx/gx_wrap.cpp HLE(GXCopyDisp)).  Tak's menus
# and boot logos lost their sides every second frame at 48:9.  GC2PC_NO_SIDESKEEP=1 at run time = T64.
file(READ "${_rec_cpp}" _rec7)
if (NOT _rec7 MATCHES "gc2pc_sideskeep")
  string(REPLACE "  if (gc2pc_keep_now) gc2pc_clear_sides(); /* gc2pc_efbsides */\n"
                 "  if (gc2pc_keep_now && !(gc2pc_keep_now & 4)) gc2pc_clear_sides(); /* gc2pc_efbsides */ /* gc2pc_sideskeep */\n" _rec7 "${_rec7}")
  if (NOT _rec7 MATCHES "gc2pc_sideskeep")
    message(WARNING "gc2pc: could not patch recording.cpp (keep the current sides of a kept picture)")
  else ()
    file(WRITE "${_rec_cpp}" "${_rec7}")
  endif ()
endif ()
# T63: a draw whose current position matrix is GX_IDENTITY (id 60: the identity the SDK's GXInit loads into matrix memory
# there) indexed past the end of the renderer's matrix table and used the last texture matrix instead: Tiger Woods PGA
# Tour 2005's boot movies (drawn as a 2D quad with GXSetCurrentMtx(GX_IDENTITY)) were mirrored and squeezed at 48:9 and
# off screen at 4:3.  The table now ends with that identity matrix, as the console's matrix memory does.
file(READ "${_sh2_cpp}" _sh4)
file(READ "${_si_cpp}" _si4)
if (NOT _sh4 MATCHES "gc2pc_idmtx")
  string(REPLACE "uniBufAttrs += fmt::format(\"\\n    postex_mtx: array<mat3x4f, {}>,\", MaxPnMtx + MaxTexMtx);"
                 "uniBufAttrs += fmt::format(\"\\n    postex_mtx: array<mat3x4f, {}>,\", MaxPnMtx + MaxTexMtx + 1); /* gc2pc_idmtx */" _sh4 "${_sh4}")
  string(REPLACE "  for (int i = 0; i < MaxTexMtx; i++) {\n    buf.append(g_gxState.texMtxs[i]);\n  }\n"
                 "  for (int i = 0; i < MaxTexMtx; i++) {\n    buf.append(g_gxState.texMtxs[i]);\n  }\n  buf.append(Mat3x4<float>{Vec4<float>{1.f, 0.f, 0.f, 0.f}, Vec4<float>{0.f, 1.f, 0.f, 0.f}, Vec4<float>{0.f, 0.f, 1.f, 0.f}}); /* gc2pc_idmtx: GX_IDENTITY */\n" _si4 "${_si4}")
  string(REPLACE "  info.uniformSize += sizeof(Mat3x4<float>) * 30;" "  info.uniformSize += sizeof(Mat3x4<float>) * 31; /* gc2pc_idmtx: + GX_IDENTITY */" _si4 "${_si4}")
  if (NOT _sh4 MATCHES "gc2pc_idmtx" OR NOT _si4 MATCHES "\\* 31; /\\* gc2pc_idmtx")
    message(WARNING "gc2pc: could not patch shader.cpp / shader_info.cpp (identity matrix)")
  else ()
    file(WRITE "${_sh2_cpp}" "${_sh4}")
    file(WRITE "${_si_cpp}" "${_si4}")
  endif ()
endif ()
# GXSetChanAmbColor / GXSetChanMatColor with GX_COLOR0 or GX_ALPHA0 change only the RGB or only the alpha byte of the
# ambient/material register on the console.  The renderer wrote the whole register, so a game that sets the material
# alpha after the colour (HAL's sysdolphin: Pokemon Colosseum, Kirby Air Ride, Melee) left the material RGB at zero and
# its lit models drew black.
set(_lit_cpp "${aurora_SOURCE_DIR}/lib/dolphin/gx/GXLighting.cpp")
file(READ "${_lit_cpp}" _lit)
if (NOT _lit MATCHES "gc2pc_chancolor")
  foreach (_r amb mat)
    string(REPLACE "(static_cast<u32>(color.b) << 8) | static_cast<u32>(color.a);\n  if (id == GX_COLOR0 || id == GX_ALPHA0) {\n    __gx->${_r}Color[0] = packed;"
"(static_cast<u32>(color.b) << 8) | static_cast<u32>(color.a);\n  { /* gc2pc_chancolor */ const u32 old = (id == GX_COLOR0 || id == GX_ALPHA0) ? __gx->${_r}Color[0] : __gx->${_r}Color[1];\n    packed = (id == GX_COLOR0 || id == GX_COLOR1) ? ((packed & 0xffffff00u) | (old & 0xffu)) : ((old & 0xffffff00u) | (packed & 0xffu)); }\n  if (id == GX_COLOR0 || id == GX_ALPHA0) {\n    __gx->${_r}Color[0] = packed;" _lit "${_lit}")
  endforeach ()
  string(REGEX MATCHALL "gc2pc_chancolor" _litn "${_lit}")
  list(LENGTH _litn _litc)
  if (NOT _litc EQUAL 2)
    message(WARNING "gc2pc: could not patch GXLighting.cpp (channel colours)")
  else ()
    file(WRITE "${_lit_cpp}" "${_lit}")
  endif ()
endif ()
# Texture-coordinate scale (BP 0x30-0x3F, "SU_SSIZE/TSIZE"): the hardware turns a texture coordinate into a texel
# position by multiplying it by this size.  The SDK sets it to the bound texture's size, so normalized coordinates
# work, and the renderer simply used coordinates as normalized.  Games that set the size themselves and pass texel
# coordinates (Star Fox Assault: every menu letter is drawn with size 1 and coordinates in texels of the 512x512 font
# sheet) sampled a clamped corner of the texture and drew nothing.  Sizes the renderer's own SDK code wrote are marked
# (bit 23, unused by the hardware) and keep the old behaviour; sizes a game wrote are applied as the hardware does:
# uv * size / texture size.
function(gc2pc_su_patch _f _a _b)
  file(READ "${_f}" _t)
  string(FIND "${_t}" "${_b}" _done)
  if (_done EQUAL -1)
    string(FIND "${_t}" "${_a}" _at)
    if (_at EQUAL -1)
      message(WARNING "gc2pc: could not patch ${_f} (texture-coordinate scale)")
    else ()
      string(REPLACE "${_a}" "${_b}" _t "${_t}")
      file(WRITE "${_f}" "${_t}")
    endif ()
  endif ()
endfunction()
# T99z91 gc2pc_pillarblack (Call of Duty: Finest Hour at 48:9: white bars beside every movie).  runtime/gx/gx_wrap.cpp sets
# gc2pc_sides_black after a frame whose 4:3 area was covered by a 2D picture and that drew nothing across the wide sides: the console
# never showed the clear colour in it, so the sides are painted black (a pillarbox) at the start of each frame instead of showing it.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.cpp"
  "namespace aurora::gfx { void gc2pc_clear_sides(); }\n"
  "namespace aurora::gfx { void gc2pc_clear_sides(); void gc2pc_black_sides(); }\nextern \"C\" int gc2pc_sides_black; /* gc2pc_pillarblack */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.cpp"
  "  if (gc2pc_keep_now && !(gc2pc_keep_now & 4)) gc2pc_clear_sides(); /* gc2pc_efbsides */ /* gc2pc_sideskeep */\n"
  "  if (gc2pc_keep_now && !(gc2pc_keep_now & 4)) gc2pc_clear_sides(); /* gc2pc_efbsides */ /* gc2pc_sideskeep */\n  if (gc2pc_sides_black) gc2pc_black_sides(); /* gc2pc_pillarblack */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.cpp"
  "void gc2pc_clear_sides() {\n"
  "/* gc2pc_pillarblack: the picture outside the game's 4:3 area painted black (colour only) */\nvoid gc2pc_black_sides() {\n  const float f = g_gx_xscale;\n  if (!(f > 0.05f && f < 0.999f)) return;\n  const auto W = static_cast<int32_t>(webgpu::g_frameBuffer.size.width), H = static_cast<int32_t>(webgpu::g_frameBuffer.size.height);\n  const int32_t cw = static_cast<int32_t>(static_cast<float>(W) * f), x0 = (W - cw) / 2, x1 = x0 + cw;\n  for (int s = 0; s < 2; ++s) {\n    const ClipRect r = s == 0 ? ClipRect{0, 0, x0, H} : ClipRect{x1, 0, W - x1, H};\n    if (r.width <= 0 || r.height <= 0) continue;\n    push_draw_command(clear::DrawData{\n        .pipeline = pipeline_ref(clear::PipelineConfig{.clearColor = true, .clearAlpha = true, .clearDepth = false}),\n        .color = wgpu::Color{.r = 0.0, .g = 0.0, .b = 0.0, .a = 1.0},\n        .depth = gx::clear_depth_value(),\n        .rect = r,\n    });\n  }\n}\nvoid gc2pc_clear_sides() {\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXManage.cpp"
  "  GX_WRITE_RAS_REG(__gx->suTs0[tcoord]);\n  GX_WRITE_RAS_REG(__gx->suTs1[tcoord]);\n  __gx->bpSent = 1;\n}"
  "  GX_WRITE_RAS_REG(__gx->suTs0[tcoord] | 0x800000u); /* gc2pc_suscale: written by the SDK code here */\n  GX_WRITE_RAS_REG(__gx->suTs1[tcoord] | 0x800000u);\n  __gx->bpSent = 1;\n}")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "    tcs.cylWrapT = reg_get(value, 1, 17) != 0;\n"
  "    tcs.cylWrapT = reg_get(value, 1, 17) != 0;\n    tcs.autoT = reg_get(value, 1, 23) != 0; /* gc2pc_suscale */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "    tcs.pointOffset = reg_get(value, 1, 19) != 0;\n"
  "    tcs.pointOffset = reg_get(value, 1, 19) != 0;\n    tcs.autoS = reg_get(value, 1, 23) != 0; /* gc2pc_suscale */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "  bool pointOffset = false;\n"
  "  bool pointOffset = false;\n  bool autoS = true, autoT = true; /* gc2pc_suscale: size written by the renderer's SDK code (or never) */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "pointOffset == rhs.pointOffset;"
  "pointOffset == rhs.pointOffset && autoS == rhs.autoS && autoT == rhs.autoT; /* gc2pc_suscale */")
# Palette slots: the renderer has 20 (GX_TLUT0-15, GX_BIGTLUT0-3).  Games with their own TLUT region callback use more
# names (Billy Hatcher: 35) and runtime/gx/gx_wrap.cpp maps each region to a renderer slot, so there are 64; raw palette
# loads (BP 0x65 from a game's own code) keep using slots 0-19 for TMEM offsets below 20 as before.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "constexpr u32 MaxTluts = 20;"
  "constexpr u32 MaxTluts = 64; /* gc2pc_tlutslots */")
# Display-copy gamma (T94).  GXSetDispCopyGamma (1.0 / 1.7 / 2.2) makes the console's display copy apply out = in^(1/gamma) to the
# picture; Aurora's version of the call is an empty function and its XFB copy shader only copies the colour.  Two more fragment entry
# points (and pipelines) apply the ramp; the present pass picks one by gc2pc_copy_gamma (0 / 1 / 2), which runtime/gx/gx_wrap.cpp sets
# at each display copy (GC2PC_NO_COPYGAMMA=1 leaves it 0 = the old picture).  Each patch is skipped with a warning if Aurora's source
# does not match; the shader entry points and the pipelines are only used when all of them were applied.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/webgpu/gpu.cpp"
  "@fragment\nfn fs_opaque(in: VertexOutput) -> @location(0) vec4<f32> {\n    let color = textureSample(efb_texture, efb_sampler, in.uv);\n    return vec4(color.rgb, 1.0);\n}\n"
  "@fragment\nfn fs_opaque(in: VertexOutput) -> @location(0) vec4<f32> {\n    let color = textureSample(efb_texture, efb_sampler, in.uv);\n    return vec4(color.rgb, 1.0);\n}\n\n// gc2pc_gamma: display copy gamma ramp, out = in^(1/gamma)\n@fragment\nfn fs_opaque_g17(in: VertexOutput) -> @location(0) vec4<f32> {\n    let color = textureSample(efb_texture, efb_sampler, in.uv);\n    return vec4(pow(clamp(color.rgb, vec3(0.0), vec3(1.0)), vec3(1.0 / 1.7)), 1.0);\n}\n\n@fragment\nfn fs_opaque_g22(in: VertexOutput) -> @location(0) vec4<f32> {\n    let color = textureSample(efb_texture, efb_sampler, in.uv);\n    return vec4(pow(clamp(color.rgb, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2)), 1.0);\n}\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/webgpu/gpu.cpp"
  "wgpu::RenderPipeline g_CopyPipeline;\n"
  "wgpu::RenderPipeline g_CopyPipeline;\nwgpu::RenderPipeline g_CopyPipelineGamma[2]; /* gc2pc_gamma */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/webgpu/gpu.cpp"
  "  g_CopyPipeline = make_copy_pipeline(\"XFB Copy Pipeline\", \"fs_opaque\", nullptr);\n"
  "  g_CopyPipeline = make_copy_pipeline(\"XFB Copy Pipeline\", \"fs_opaque\", nullptr);\n  g_CopyPipelineGamma[0] = make_copy_pipeline(\"XFB Copy Pipeline (gamma 1.7)\", \"fs_opaque_g17\", nullptr); /* gc2pc_gamma */\n  g_CopyPipelineGamma[1] = make_copy_pipeline(\"XFB Copy Pipeline (gamma 2.2)\", \"fs_opaque_g22\", nullptr);\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/webgpu/gpu.hpp"
  "extern wgpu::RenderPipeline g_CopyPipeline;\n"
  "extern wgpu::RenderPipeline g_CopyPipeline;\nextern wgpu::RenderPipeline g_CopyPipelineGamma[2]; /* gc2pc_gamma */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/aurora.cpp"
  "#include \"tracy/Tracy.hpp\"\n"
  "#include \"tracy/Tracy.hpp\"\nextern \"C\" int gc2pc_copy_gamma; /* gc2pc_gamma: 0 = 1.0, 1 = 1.7, 2 = 2.2 (runtime/gx/gx_wrap.cpp) */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/aurora.cpp"
  "        pass.SetPipeline(webgpu::g_CopyPipeline);\n        pass.SetBindGroup(0, presentBindGroup, 0, nullptr);"
  "        { const int gc2pcG = gc2pc_copy_gamma; /* gc2pc_gamma */\n          pass.SetPipeline((gc2pcG == 1 || gc2pcG == 2) && webgpu::g_CopyPipelineGamma[gc2pcG - 1] ? webgpu::g_CopyPipelineGamma[gc2pcG - 1] : webgpu::g_CopyPipeline); }\n        pass.SetBindGroup(0, presentBindGroup, 0, nullptr);")
# T99h-undo: hidden relief frames (gc2pc_relief, Test 110) are taken out again from an Aurora copy that already got them.
file(READ "${aurora_SOURCE_DIR}/lib/aurora.cpp" _au)
if (_au MATCHES "gc2pc_relief")
  string(REPLACE "extern \"C\" int gc2pc_relief_frame; /* gc2pc_relief */\nvoid end_frame() noexcept {\n  ZoneScoped;\n  const bool gc2pcRelief = gc2pc_relief_frame != 0; /* gc2pc_relief */\n  gc2pc_relief_frame = 0;\n" "void end_frame() noexcept {\n  ZoneScoped;\n" _au "${_au}")
  string(REPLACE "  gfx::end_frame([rmlBindGroup = std::move(rmlBindGroup), rmlOverlay, viewport, gc2pcRelief, /* gc2pc_relief */\n" "  gfx::end_frame([rmlBindGroup = std::move(rmlBindGroup), rmlOverlay, viewport,\n" _au "${_au}")
  string(REPLACE "      if (window::is_presentable() && g_surface && !gc2pcRelief) { /* gc2pc_relief */\n" "      if (window::is_presentable() && g_surface) {\n" _au "${_au}")
  string(REPLACE "    } else if (!gc2pcRelief) { /* gc2pc_relief */\n" "    } else {\n" _au "${_au}")
  if (_au MATCHES "gc2pc_relief|gc2pcRelief")
    message(WARNING "gc2pc: could not fully remove the relief-frame patch from aurora.cpp: delete the build folder's aurora-src so it is fetched again")
  endif ()
  file(WRITE "${aurora_SOURCE_DIR}/lib/aurora.cpp" "${_au}")
endif ()
# T99z57 gc2pc_framegen: gc2pc's own frame generation (runtime/patches/framegen.inc; F1 > Frame generation;
# GC2PC_NO_FRAMEGEN=1 keeps it off).  The present step of end_frame hands each real frame to it; the render worker shows the
# real frame that waits after its in-between picture when it is due.  Needs the gc2pc_gamma patch above (same present pipelines).
file(READ "${aurora_SOURCE_DIR}/lib/aurora.cpp" _au)
if (NOT _au MATCHES "gc2pc_framegen" AND _au MATCHES "gc2pc_gamma")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/framegen.inc" _gc2pcFg)
  string(REPLACE "void shutdown() noexcept {\n#ifdef AURORA_ENABLE_GX\n  gx::fifo::shutdown();\n  gfx::render_worker::synchronize();\n"
"#ifdef AURORA_ENABLE_GX\n${_gc2pcFg}\n#endif\nvoid shutdown() noexcept {\n#ifdef AURORA_ENABLE_GX\n  gx::fifo::shutdown();\n  gfx::render_worker::synchronize();\n  gc2pc_fg::shutdown(); /* gc2pc_framegen */\n" _au "${_au}")
  string(REPLACE "    const bool canPresent = currentTexture && currentView;\n"
"    const bool canPresent = currentTexture && currentView;\n    if (canPresent && gc2pc_fg::frame(encoder, viewport, imguiDrawData, afterSubmitCallbacks, currentView, static_cast<bool>(rmlBindGroup))) { /* gc2pc_framegen */\n      return;\n    }\n" _au "${_au}")
  if (NOT _au MATCHES "gc2pc_fg::frame\\(" OR NOT _au MATCHES "namespace gc2pc_fg_gpu" OR NOT _au MATCHES "gc2pc_fg::shutdown\\(\\)")
    message(WARNING "gc2pc: could not patch aurora.cpp (frame generation)")
  else ()
    file(WRITE "${aurora_SOURCE_DIR}/lib/aurora.cpp" "#include <atomic>\n#include <chrono>\n#include <cstdlib>\n#include <SDL3/SDL_timer.h>\nnamespace aurora::gfx::render_worker { extern void (*gc2pc_fg_pump_hook)(bool idle); }\n${_au}
#ifdef AURORA_ENABLE_GX
/* gc2pc_framegen: setting and counters for the runtime (runtime/platform_aurora.cpp) */
extern \"C\" void gc2pc_fg_set(int on, float refresh_hz) {
  aurora::gc2pc_fg::g_want.store(on, std::memory_order_relaxed);
  aurora::gc2pc_fg::g_refresh.store(refresh_hz, std::memory_order_relaxed);
}
extern \"C\" void gc2pc_fg_set_repeat(int on) { aurora::gc2pc_fg::g_repeat.store(on, std::memory_order_relaxed); }
extern \"C\" void gc2pc_fg_get(unsigned* real_frames, unsigned* generated_frames, int* status, int* reason) {
  if (real_frames) *real_frames = aurora::gc2pc_fg::g_nReal.load(std::memory_order_relaxed);
  if (generated_frames) *generated_frames = aurora::gc2pc_fg::g_nGen.load(std::memory_order_relaxed);
  if (status) *status = aurora::gc2pc_fg::g_status.load(std::memory_order_relaxed);
  if (reason) *reason = aurora::gc2pc_fg::g_reason.load(std::memory_order_relaxed);
}
#endif
")
  endif ()
endif ()
set(_rw_cpp "${aurora_SOURCE_DIR}/lib/gfx/render_worker.cpp")
file(READ "${_rw_cpp}" _rw)
if (NOT _rw MATCHES "gc2pc_fg_pump_hook")
  string(REPLACE "namespace aurora::gfx::render_worker {\nnamespace {\n"
"namespace aurora::gfx::render_worker {\nvoid (*gc2pc_fg_pump_hook)(bool idle) = nullptr; /* gc2pc_framegen: runtime/patches/framegen.inc */\nnamespace {\n" _rw "${_rw}")
  string(REPLACE "    bool closed = false;\n    auto item = g_queue.pop_for(IdlePumpInterval, closed);"
"    bool closed = false;\n    if (gc2pc_fg_pump_hook) gc2pc_fg_pump_hook(g_queue.size() == 0); /* gc2pc_framegen */\n    auto item = g_queue.pop_for(IdlePumpInterval, closed);" _rw "${_rw}")
  if (NOT _rw MATCHES "gc2pc_fg_pump_hook\\(g_queue" OR NOT _rw MATCHES "= nullptr; /\\* gc2pc_framegen")
    message(WARNING "gc2pc: could not patch render_worker.cpp (frame generation timing)")
  else ()
    file(WRITE "${_rw_cpp}" "${_rw}")
  endif ()
endif ()
# T99z77 gc2pc_presentcrop: the present pass can show part of the EFB, stretched over the screen area.  runtime/gx/gx_wrap.cpp sets
# gc2pc_present_crop (u0 v0 u1 v1 of the EFB, dl dr of the screen area) at each display copy, for VIConfigurePan (gc2pc_vipan) and for
# field modes whose EFB is taller than the shown lines (gc2pc_fieldefb); {0 0 1 1 0 1} = the whole EFB, as before.  end_frame draws the
# picture larger so that part covers the screen area; the scissor keeps the rest out; a cropped picture is sampled directly (no
# resampling to the larger size), and frame generation (runtime/patches/framegen.inc, inlined in aurora.cpp) steps aside for it.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/aurora.cpp"
  "extern \"C\" int gc2pc_copy_gamma; /* gc2pc_gamma: 0 = 1.0, 1 = 1.7, 2 = 2.2 (runtime/gx/gx_wrap.cpp) */\n"
  "extern \"C\" int gc2pc_copy_gamma; /* gc2pc_gamma: 0 = 1.0, 1 = 1.7, 2 = 2.2 (runtime/gx/gx_wrap.cpp) */\nextern \"C\" float gc2pc_present_crop[6]; /* gc2pc_presentcrop: the part of the EFB to show (runtime/gx/gx_wrap.cpp, T99z77) */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/aurora.cpp"
  "void set_present_viewport(const wgpu::RenderPassEncoder& pass, const gfx::Viewport& viewport, uint32_t surfaceWidth,\n                          uint32_t surfaceHeight) noexcept {\n  pass.SetViewport(viewport.left, viewport.top, viewport.width, viewport.height, viewport.znear, viewport.zfar);\n  const auto scissorX = clamp_scissor_coord(std::floor(viewport.left), surfaceWidth);\n  const auto scissorY = clamp_scissor_coord(std::floor(viewport.top), surfaceHeight);\n  const auto scissorRight = clamp_scissor_coord(std::ceil(viewport.left + viewport.width), surfaceWidth);\n  const auto scissorBottom = clamp_scissor_coord(std::ceil(viewport.top + viewport.height), surfaceHeight);\n"
  "/* gc2pc_presentcrop: a picture cropped by end_frame is drawn larger than the screen area (its viewport is bigger than the fitted one);\n * 'shown' gets the screen area, where the scissor goes */\nbool gc2pc_present_cropped(const gfx::Viewport& viewport, uint32_t surfaceWidth, uint32_t surfaceHeight, gfx::Viewport* shown) noexcept {\n  const auto& ps = webgpu::present_source();\n  const auto fit = webgpu::calculate_present_viewport(surfaceWidth, surfaceHeight, ps.size.width, ps.size.height);\n  if (!(fit.width > 0.f) || (viewport.width <= fit.width + 1.f && viewport.height <= fit.height + 1.f)) {\n    return false;\n  }\n  if (shown != nullptr) {\n    float dl = gc2pc_present_crop[4], dr = gc2pc_present_crop[5];\n    if (!(dr > dl) || dl < 0.f || dr > 1.f) {\n      dl = 0.f;\n      dr = 1.f;\n    }\n    *shown = fit;\n    shown->left = fit.left + dl * fit.width;\n    shown->width = (dr - dl) * fit.width;\n  }\n  return true;\n}\n\nvoid set_present_viewport(const wgpu::RenderPassEncoder& pass, const gfx::Viewport& viewport, uint32_t surfaceWidth,\n                          uint32_t surfaceHeight) noexcept {\n  pass.SetViewport(viewport.left, viewport.top, viewport.width, viewport.height, viewport.znear, viewport.zfar);\n  gfx::Viewport sv = viewport; /* gc2pc_presentcrop */\n  gc2pc_present_cropped(viewport, surfaceWidth, surfaceHeight, &sv);\n  const auto scissorX = clamp_scissor_coord(std::floor(sv.left), surfaceWidth);\n  const auto scissorY = clamp_scissor_coord(std::floor(sv.top), surfaceHeight);\n  const auto scissorRight = clamp_scissor_coord(std::ceil(sv.left + sv.width), surfaceWidth);\n  const auto scissorBottom = clamp_scissor_coord(std::ceil(sv.top + sv.height), surfaceHeight);\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/aurora.cpp"
  "  const auto viewport = webgpu::calculate_present_viewport(webgpu::g_graphicsConfig.surfaceConfiguration.width,\n                                                           webgpu::g_graphicsConfig.surfaceConfiguration.height,\n                                                           presentSource.size.width, presentSource.size.height);\n"
  "  auto viewport = webgpu::calculate_present_viewport(webgpu::g_graphicsConfig.surfaceConfiguration.width,\n                                                     webgpu::g_graphicsConfig.surfaceConfiguration.height,\n                                                     presentSource.size.width, presentSource.size.height);\n  { /* gc2pc_presentcrop (T99z77): only part of the EFB is shown (u0 v0 u1 v1 of the EFB, over the screen area's dl..dr): the picture\n     * is drawn larger, so that part covers the screen area, and the scissor (set_present_viewport) keeps the rest out */\n    const float* cr = gc2pc_present_crop;\n    const float dl = cr[5] > cr[4] ? cr[4] : 0.f, dr = cr[5] > cr[4] ? cr[5] : 1.f;\n    if (viewport.width > 0.f && cr[2] > cr[0] && cr[3] > cr[1] &&\n        (cr[0] > 0.001f || cr[1] > 0.001f || cr[2] < 0.999f || cr[3] < 0.999f)) {\n      const float w = (dr - dl) * viewport.width / (cr[2] - cr[0]), h = viewport.height / (cr[3] - cr[1]);\n      if (w <= 8192.f && h <= 8192.f) {\n        viewport.left = viewport.left + dl * viewport.width - cr[0] * w;\n        viewport.top -= cr[1] * h;\n        viewport.width = w;\n        viewport.height = h;\n      }\n    }\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/aurora.cpp"
  "        const auto& resampledSource = webgpu::resample_present_source(encoder, viewport);\n        presentBindGroup = webgpu::create_copy_bind_group(resampledSource);\n"
  "        const bool gc2pcCrop = gc2pc_present_cropped(viewport, webgpu::g_graphicsConfig.surfaceConfiguration.width,\n                                                     webgpu::g_graphicsConfig.surfaceConfiguration.height, nullptr); /* gc2pc_presentcrop */\n        const auto& resampledSource = gc2pcCrop ? webgpu::present_source() : webgpu::resample_present_source(encoder, viewport);\n        presentBindGroup = webgpu::create_copy_bind_group(resampledSource);\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/aurora.cpp"
  "  if (!want || rml || env_off() || g_gpu.failed) {\n"
  "  if (!want || rml || env_off() || g_gpu.failed ||\n      gc2pc_present_cropped(viewport, webgpu::g_graphicsConfig.surfaceConfiguration.width,\n                            webgpu::g_graphicsConfig.surfaceConfiguration.height, nullptr)) { /* gc2pc_presentcrop: not for a cropped picture */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "  const auto idx = reg_get(value, 10, 0);\n  if (idx < MaxTluts) {"
  "  const auto idx = reg_get(value, 10, 0);\n  if (idx < 20u) { /* gc2pc_tlutslots */")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "buf.append(Vec4{static_cast<f32>(scale.scaleS) + 1.0f, static_cast<f32>(scale.scaleT) + 1.0f, 0.0f, 0.0f});"
  "buf.append(Vec4{static_cast<f32>(scale.scaleS) + 1.0f, static_cast<f32>(scale.scaleT) + 1.0f, (scale.autoS && scale.autoT) ? 0.0f : 1.0f, 0.0f}); /* gc2pc_suscale */")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "uvIn = fmt::format(\"tex{0}_uv\", underlying(stage.texCoordId));"
  "uvIn = fmt::format(\"mix(tex{0}_uv, tex{0}_uv * ubuf.texcoord_scale[{0}].xy / ubuf.tex{1}_size_bias.xy, ubuf.texcoord_scale[{0}].z)\", underlying(stage.texCoordId), underlying(stage.texMapId)); /* gc2pc_suscale */")
# T99x: a vertex format the renderer reads out of step with the game's draws can carry component type 6 or 7 (invalid) for a
# colour, or 5..7 for another attribute.  Aurora aborted the whole game there (F-Zero GX: "fetch_color_attr: Unimplemented
# GXCompType(7)" at frame 91).  Such a colour is now read as RGBA8 (4 bytes) and such an attribute as F32, with a warning: that draw
# may look wrong, the game goes on.  GC2PC_NO_BADFMT=1 at run time: abort as before.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  default:\n    Log.fatal(\"fetch_color_attr: Unimplemented {}\", static_cast<GXCompType>(mapping.compType));"
  "  default: /* gc2pc_badfmt */\n    if (::getenv(\"GC2PC_NO_BADFMT\")) Log.fatal(\"fetch_color_attr: Unimplemented {}\", static_cast<GXCompType>(mapping.compType));\n    { static unsigned gc2pcN = 0; if (gc2pcN++ < 5) Log.warn(\"gc2pc T99x: colour format {} is not a valid one (vertex format out of step with the draw): read as RGBA8\", static_cast<int>(mapping.compType)); }\n    return fmt::format(\"fetch_rgba8(&{}, {}, {})\", buf, offs, le);")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  default:\n    Log.fatal(\"fetch_attr: Unimplemented {}\", static_cast<GXCompType>(mapping.compType));"
  "  default: /* gc2pc_badfmt */\n    if (::getenv(\"GC2PC_NO_BADFMT\")) Log.fatal(\"fetch_attr: Unimplemented {}\", static_cast<GXCompType>(mapping.compType));\n    { static unsigned gc2pcN = 0; if (gc2pcN++ < 5) Log.warn(\"gc2pc T99x: component type {} is not a valid one (vertex format out of step with the draw): read as F32\", static_cast<int>(mapping.compType)); }\n    return fmt::format(\"fetch_f32_{}(&{}, {}, {})\", mapping.cnt, buf, offs, le);")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/attr_fmt.cpp"
  "    case GX_RGBX8:\n    case GX_RGBA8:\n      return 4;\n    }\n  default:"
  "    case GX_RGBX8:\n    case GX_RGBA8:\n      return 4;\n    }\n    if (!::getenv(\"GC2PC_NO_BADFMT\")) return 4; /* gc2pc_badfmt: colour formats 6/7 are invalid: 4 bytes */\n    [[fallthrough]];\n  default:")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/attr_fmt.cpp"
  "    default:\n      Log.fatal(\"comp_type_size: Unsupported component type {}\", type);"
  "    default: /* gc2pc_badfmt2 */\n      if (!::getenv(\"GC2PC_NO_BADFMT\")) return 4;\n      Log.fatal(\"comp_type_size: Unsupported component type {}\", type);")
# T99y: the renderer builds shader pipelines on its own thread, but while it builds one the render thread can hardly get the GPU
# device (NFL Blitz 2003: 0.9-1.3 s waits at frame start at its menus and loading screens, sound buffer drained).  After building one,
# with more queued, the pipeline thread now pauses for as long as the build took (half as long for pipelines a draw is waiting for;
# twice as long for the start-up rebuild from pipeline_cache.db), at most 100 ms, so frames keep coming while pipelines are built.
# GC2PC_NO_PIPETHROTTLE=1 at run time = no pauses.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/pipeline_cache.cpp"
  "      auto& source = !g_pipelineQueue.empty() ? g_pipelineQueue : g_backgroundPipelineQueue;\n"
  "      auto& source = !g_pipelineQueue.empty() ? g_pipelineQueue : g_backgroundPipelineQueue;\n      gc2pcBackground = g_pipelineQueue.empty(); /* gc2pc_pipethrottle */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/pipeline_cache.cpp"
  "  bool hasMore = false;\n  while (g_hasPipelineThread"
  "  bool hasMore = false;\n  bool gc2pcBackground = false; /* gc2pc_pipethrottle2 */\n  while (g_hasPipelineThread")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/pipeline_cache.cpp"
  "    auto result = pending.create();\n"
  "    const auto gc2pcT0 = std::chrono::steady_clock::now(); /* gc2pc_pipethrottle3 */\n    auto result = pending.create();\n    const auto gc2pcBuilt = std::chrono::steady_clock::now() - gc2pcT0;\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/pipeline_cache.cpp"
  "    notify_pipeline_ready(true, pipelineCount);\n"
  "    notify_pipeline_ready(true, pipelineCount);\n    if (g_hasPipelineThread && hasMore && !::getenv(\"GC2PC_NO_PIPETHROTTLE\")) { /* gc2pc_pipethrottle4 */\n      auto gc2pcPause = gc2pcBackground ? gc2pcBuilt * 2 : gc2pcBuilt / 2;\n      if (gc2pcPause > std::chrono::milliseconds{100}) gc2pcPause = std::chrono::milliseconds{100};\n      std::this_thread::sleep_for(gc2pcPause);\n    }\n")
# T99x/T99y: the patches above call getenv: make sure <cstdlib> is there.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp" "#include \"../gfx/hash.hpp\"\n" "#include <cstdlib> /* gc2pc_cstdlib */\n#include \"../gfx/hash.hpp\"\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/attr_fmt.cpp" "#include \"gx.hpp\"\n" "#include <cstdlib> /* gc2pc_cstdlib */\n#include \"gx.hpp\"\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/pipeline_cache.cpp" "#include \"pipeline_cache.hpp\"\n" "#include <cstdlib> /* gc2pc_cstdlib */\n#include \"pipeline_cache.hpp\"\n")
# T99z67 gc2pc_dawnkeep: after the start-up rebuild of pipeline_cache.db the renderer deleted every Dawn shader-cache entry not used
# so far in the run, including those for render targets the rebuild does not cover; they were compiled again (and popped in) in
# every run.  The cache is kept unless it passes 512 MB.  GC2PC_NO_DAWNKEEP=1 at run time = prune at every start as before.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/webgpu/gpu_cache.cpp"
  "void cache_prune() {\n  std::lock_guard lock(cache_mutex);\n"
  "void cache_prune() {\n  std::lock_guard lock(cache_mutex);\n  { /* gc2pc_dawnkeep (T99z67): the prune drops every shader not used before the start-up rebuild finished, which also took the\n     * ones for render targets that rebuild never covers; they were built again (and popped in) in every run.  Kept unless the file\n     * passes 512 MB.  GC2PC_NO_DAWNKEEP=1: prune at every start as before. */\n    std::error_code gc2pcEc;\n    const auto gc2pcSize = std::filesystem::file_size(cache_path(), gc2pcEc);\n    if (!::getenv(\"GC2PC_NO_DAWNKEEP\") && (gc2pcEc || gc2pcSize < (512ull << 20))) {\n      Log.info(\"gc2pc: Dawn cache kept as it is ({} MB; pruned only above 512 MB)\", gc2pcEc ? 0ull : static_cast<unsigned long long>(gc2pcSize >> 20));\n      return;\n    }\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/webgpu/gpu_cache.cpp" "#include <cstring>\n" "#include <cstdlib> /* gc2pc_cstdlib */\n#include <cstring>\n")
set(_gxc_cpp "${aurora_SOURCE_DIR}/lib/gx/gx.cpp")
file(READ "${_gxc_cpp}" _gxc)
if (NOT _gxc MATCHES "gc2pc_zequal")
  string(REPLACE "  case GX_EQUAL:\n    return wgpu::CompareFunction::Equal;" "  case GX_EQUAL: /* gc2pc_zequal */\n    return UseReversedZ ? wgpu::CompareFunction::GreaterEqual : wgpu::CompareFunction::LessEqual;" _gxc "${_gxc}")
  if (NOT _gxc MATCHES "gc2pc_zequal")
    message(WARNING "gc2pc: could not patch gx.cpp (depth EQUAL)")
  else ()
    file(WRITE "${_gxc_cpp}" "${_gxc}")
  endif ()
endif ()
set(_txh_hpp "${aurora_SOURCE_DIR}/lib/gx/texture.hpp")
file(READ "${_txh_hpp}" _txh)
if (NOT _txh MATCHES "gc2pc_cache768")
  string(REPLACE "constexpr uint64_t ContentCacheBudgetBytes = 128ull * 1024ull * 1024ull;" "constexpr uint64_t ContentCacheBudgetBytes = 768ull * 1024ull * 1024ull; /* gc2pc_cache768 */" _txh "${_txh}")
  file(WRITE "${_txh_hpp}" "${_txh}")
endif ()

# Textures and palettes set by raw GPU register writes (game-built display lists such as JSystem's, or the game's own
# translated SDK texture code) carry a guest physical address the renderer never learned to read: resolve it to guest
# memory, and palettes by texture-memory slot as the hardware does (runtime/patches/rawtex.inc).  Fixes Super Mario
# Sunshine's garbage textures.
file(READ "${_txc_cpp}" _txc)
if (_txc MATCHES "obj.texDataVersion = gc2pc_frame_no;")   # upgrade the first version of this patch (re-hashed every frame)
  string(REPLACE "extern \"C\" unsigned gc2pc_frame_no;" "extern \"C\" unsigned gc2pc_raw_version(const void* p, unsigned bytes);" _txc "${_txc}")
  string(REPLACE "obj.texDataVersion = gc2pc_frame_no; /* raw textures are re-checked (hashed) once per frame */" "obj.texDataVersion = gc2pc_raw_version(obj.data, obj.width() * obj.height() * 4 + 64); /* re-hashed when the game flushed that memory */" _txc "${_txc}")
  file(WRITE "${_txc_cpp}" "${_txc}")
endif ()
if (NOT _txc MATCHES "gc2pc_rawtex")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/rawtex.inc" _rawtex)
  string(REPLACE "void resolve_sampled_textures(const ShaderInfo& info) noexcept {" "${_rawtex}\nvoid resolve_sampled_textures(const ShaderInfo& info) noexcept {" _txc "${_txc}")
  string(REPLACE "    GXTexObj_ obj = g_gxState.loadedTextures[i];\n    auto& textureBind = g_gxState.textures[i];\n"
"    GXTexObj_ obj = g_gxState.loadedTextures[i];\n    auto& textureBind = g_gxState.textures[i];\n    GXTlutObj_ gc2pcTlut{};\n    const bool gc2pcRaw = gc2pc_raw_prepare(obj, i, gc2pcTlut); /* gc2pc_rawtex */\n    if (gc2pcRaw) {\n      obj.texDataVersion = gc2pc_raw_version(obj.data, obj.width() * obj.height() * 4 + 64); /* re-hashed when the game flushed that memory */\n      const auto& b = textureBind.texObj;\n      if (textureBind.generation == s_bindGeneration && textureBind.ref && b.texObjId == 0 && b.data == obj.data && b.image0 == obj.image0 &&\n          b.mode0 == obj.mode0 && b.mode1 == obj.mode1 && b.flags == obj.flags && b.userData == obj.userData && b.texDataVersion == obj.texDataVersion) {\n        touch_bound_texture(obj);\n        continue;\n      }\n    }\n" _txc "${_txc}")
  string(REPLACE "    if (is_palette_format(obj.format())) {"
"    if (gc2pcRaw && is_palette_format(obj.format())) {\n      if (gc2pcTlut.data != nullptr) {\n        if (copyRef != nullptr) {\n          handle = resolve_dynamic_palette_texture(obj, *copyRef, gc2pcTlut);\n        } else if (obj.has_data()) {\n          handle = texture::resolve_static_palette_texture(obj, gc2pcTlut);\n        }\n      }\n    } else if (is_palette_format(obj.format())) {" _txc "${_txc}")
  if (NOT _txc MATCHES "gc2pcRaw && is_palette_format")
    message(WARNING "gc2pc: could not patch texture.cpp (raw texture registers)")
  else ()
    file(WRITE "${_txc_cpp}" "${_txc}")
  endif ()
endif ()
set(_rg_cpp "${aurora_SOURCE_DIR}/lib/gx/regs.cpp")
file(READ "${_rg_cpp}" _rg)
if (NOT _rg MATCHES "gc2pc_rawtex")
  string(REPLACE "    slot.image3 = value;\n    break;" "    slot.image3 = value;\n    ::aurora::gx::gc2pc_rawtex_image3(texMapId, value); /* gc2pc_rawtex */\n    break;" _rg "${_rg}")
  string(REPLACE "      regs[base + 0x14 + i] = {bp_tex, DirtyTextures}; // Image3" "      regs[base + 0x14 + i] = {bp_tex, DirtyTextures, /* alwaysHandle: gc2pc_rawtex */ true}; // Image3" _rg "${_rg}")
  string(REPLACE "    slot.numEntries = static_cast<u16>(reg_get(value, 10, 10) + 1);\n  }"
                 "    slot.numEntries = static_cast<u16>(reg_get(value, 10, 10) + 1);\n  } else {\n    ::aurora::gx::gc2pc_rawtlut_load(idx, g_gxState.bpRegCache[0x64], reg_get(value, 10, 10) + 1);\n  }" _rg "${_rg}")
  if (NOT _rg MATCHES "gc2pc_rawtlut_load\\(idx" OR NOT _rg MATCHES "alwaysHandle: gc2pc_rawtex")
    message(WARNING "gc2pc: could not patch regs.cpp (raw texture registers)")
  else ()
    file(WRITE "${_rg_cpp}" "namespace aurora::gx { void gc2pc_rawtex_image3(unsigned, unsigned) noexcept; void gc2pc_rawtlut_load(unsigned, unsigned, unsigned) noexcept; }\n${_rg}")
  endif ()
endif ()

# A palette load written as raw registers (BP 0x65) gives its size in 16-entry lines (the SDK's GX_TLUT_16 = 1,
# GX_TLUT_256 = 16); the renderer's own encoding gives entries - 1.  Raw loads were read the renderer's way, so a
# 16-colour palette had 2 entries and a 256-colour one 17: letters of Star Fox Assault's font (4-bit, 16 colours)
# used colours that did not exist and came out invisible.
file(READ "${_rg_cpp}" _rg2)
if (NOT _rg2 MATCHES "gc2pc_tlutcount")
  string(REPLACE "gc2pc_rawtlut_load(idx, g_gxState.bpRegCache[0x64], reg_get(value, 10, 10) + 1);"
                 "gc2pc_rawtlut_load(idx, g_gxState.bpRegCache[0x64], reg_get(value, 11, 10) * 16u); /* gc2pc_tlutcount */" _rg2 "${_rg2}")
  if (NOT _rg2 MATCHES "gc2pc_tlutcount")
    message(WARNING "gc2pc: could not patch regs.cpp (raw palette size)")
  else ()
    file(WRITE "${_rg_cpp}" "${_rg2}")
  endif ()
endif ()

# A fog type the renderer has no formula for (the register has 16 codes; 1, 3, 8, 9 and 11 are not GX fog types, and a
# garbage value reached it in Crash Tag Team Racing) stopped the game with "invalid fog type".  Such a type now draws
# without fog.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "      DEFAULT_FATAL(\"invalid fog type {}\", config.fogType);"
  "    default: /* gc2pc_fogtype: not a fog type: no fog */\n      fragmentFn += \"\\n    var fogZ = 0.0;\";\n      break;")

# T99z47 gc2pc_indscalehi (Super Monkey Ball 2 stopped after clearing a stage: "unhandled indirect scale 12").  The
# indirect-texture scale field has 4 bits; the hardware divides the coordinate by 2^n for every value (Dolphin shifts by
# it).  The renderer only knew 0..8 (1..256).  9..15 now divide by 512..32768 instead of stopping the game.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "    default:\n      FATAL(\"unhandled indirect scale {}\", underlying(s));\n    }\n  };"
  "    default: { /* gc2pc_indscalehi */\n      static const std::string_view hi[] = {\"(1.0 / 512.0)\"sv, \"(1.0 / 1024.0)\"sv, \"(1.0 / 2048.0)\"sv, \"(1.0 / 4096.0)\"sv, \"(1.0 / 8192.0)\"sv, \"(1.0 / 16384.0)\"sv, \"(1.0 / 32768.0)\"sv};\n      const unsigned v = static_cast<unsigned>(underlying(s));\n      return v >= 9 && v <= 15 ? hi[v - 9] : \"1.0\"sv;\n    }\n    }\n  };")

# The renderer keeps a pipeline cache on disk (pipeline_cache.db) and builds every pipeline in it at startup.  Rows
# written by older builds can decode to impossible settings: Crash Tag Team Racing stopped before its first frame with
# "invalid fog type 212" and then "invalid depth fn 14615280", both from initialize_pipeline_cache (PC backtrace).  The
# cache version is moved to a gc2pc number (older rows are deleted on load) and every row is checked before use.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/pipeline.hpp"
  "constexpr uint32_t GXPipelineConfigVersion = 13;"
  "constexpr uint32_t GXPipelineConfigVersion = 0x67633d01; /* gc2pc_cachever (aurora 13) */")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/pipeline_cache.cpp"
  "    if (config.version != configVersion) {\n      continue;\n    }\n"
  "    if (config.version != configVersion) {\n      continue;\n    }\n    if constexpr (std::is_same_v<PipelineConfig, gx::PipelineConfig>) { /* gc2pc_cachecheck */\n      const auto& sc = config.shaderConfig;\n      if (static_cast<uint32_t>(config.depthFunc) > 7 || static_cast<uint32_t>(config.cullMode) > 3 || static_cast<uint32_t>(config.blendMode) > 3 ||\n          static_cast<uint32_t>(config.blendFacSrc) > 7 || static_cast<uint32_t>(config.blendFacDst) > 7 || static_cast<uint32_t>(config.blendOp) > 15 ||\n          sc.fogType > 15 || sc.tevStageCount > 16 || sc.numIndStages > 4) {\n        continue;\n      }\n    }\n")
# The checks above did not cover the alpha test: SSX Tricky stopped at boot with "invalid alpha compare op 16842752" (a
# garbage row or command).  Rows with an impossible alpha test are skipped, and an impossible value that still reaches the
# shader builder draws with the alpha test it falls back to instead of stopping the game.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/pipeline_cache.cpp"
  "sc.fogType > 15 || sc.tevStageCount > 16 || sc.numIndStages > 4) {"
  "sc.fogType > 15 || sc.tevStageCount > 16 || sc.numIndStages > 4 || /* gc2pc_alphacheck */\n          static_cast<uint32_t>(sc.alphaCompare.op) > 3 || static_cast<uint32_t>(sc.alphaCompare.comp0) > 7 || static_cast<uint32_t>(sc.alphaCompare.comp1) > 7) {")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "      DEFAULT_FATAL(\"invalid alpha compare op {}\", underlying(config.alphaCompare.op));"
  "    default: /* gc2pc_alphaop: not an alpha op: AND */\n      pass = alpha_compare_and(comp0, comp1);\n      break;")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "    DEFAULT_FATAL(\"invalid alpha comp {}\", underlying(comp));"
  "  default: /* gc2pc_alphacomp: not a comparison: always passes */\n    return alpha_compare_const(true);")
# T99z44 gc2pc_embossaxes (Super Smash Bros. Melee: some items, the barrel among them, had a hard diagonal pattern over them).
# Emboss bump mapping (GX_TG_BUMP0-7) samples a height map twice, once shifted by the light direction projected on the
# vertex's tangent and binormal, and subtracts the two.  The NBT data holds normal, binormal, tangent; on the console (and in
# Dolphin, which draws these items right) the s shift is taken from the second vector and the t shift from the third.  The
# renderer had them the other way round, so on Melee's 16x64 bump maps the two samples no longer lined up and the height map's
# lines showed through.  GC2PC_NO_EMBOSSAXES=1: as before.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "constexpr bool is_emboss_texgen(GXTexGenType type) noexcept {"
  "static const char* gc2pc_emb_vec(bool s) { /* gc2pc_embossaxes */\n  static int off = -1;\n  if (off < 0) off = std::getenv(\"GC2PC_NO_EMBOSSAXES\") != nullptr;\n  return (s != (off != 0)) ? \"in_binrm\" : \"in_tangent\";\n}\nconstexpr bool is_emboss_texgen(GXTexGenType type) noexcept {")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "\"\\n    let bump_tan{0} = vec4f(in_tangent, 0.0) * ubuf.nrm_mtx[in_pnmtxidx];\"\n          \"\\n    let bump_bin{0} = vec4f(in_binrm, 0.0) * ubuf.nrm_mtx[in_pnmtxidx];\""
  "\"\\n    let bump_tan{0} = vec4f({3}, 0.0) * ubuf.nrm_mtx[in_pnmtxidx];\" /* gc2pc_embossaxes2 */\n          \"\\n    let bump_bin{0} = vec4f({4}, 0.0) * ubuf.nrm_mtx[in_pnmtxidx];\"")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "          i, lightIdx, tcg.embossSrc);"
  "          i, lightIdx, tcg.embossSrc, gc2pc_emb_vec(true), gc2pc_emb_vec(false)); /* gc2pc_embossaxes3 */")
# T65c: Crash Tag Team Racing stopped at its first frame with a shader the renderer could not compile ("var lighting = ;",
# "var diff = ;"): a colour channel whose ambient source and diffuse function are not valid GX values.  They can only come
# from a pipeline-cache row (pipeline_cache.db, rebuilt at start-up), as the earlier "invalid fog type" rows did; the register
# decode cannot produce them.  Rows with impossible colour-channel settings are skipped, and the shader builder falls back to
# a plain value instead of writing an empty expression.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/pipeline_cache.cpp"
  "static_cast<uint32_t>(sc.alphaCompare.comp1) > 7) {"
  "static_cast<uint32_t>(sc.alphaCompare.comp1) > 7 || /* gc2pc_chancheck */\n          [&sc] { for (const auto& c : sc.colorChannels) { if (static_cast<uint32_t>(c.matSrc) > 1 || static_cast<uint32_t>(c.ambSrc) > 1 || static_cast<uint32_t>(c.diffFn) > 2 || static_cast<uint32_t>(c.attnFn) > 2) { return true; } } return false; }()) {")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  if (!cc.lightingEnabled) {\n    return fmt::format("
  "  if (matSrc.empty()) { matSrc = \"vec4f(1.0)\"; } /* gc2pc_chanfix: not a colour source */\n  if (ambSrc.empty()) { ambSrc = \"vec4f(0.0)\"; }\n  if (!cc.lightingEnabled) {\n    return fmt::format(")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  } else if (diffFn == GX_DF_CLAMP) {\n    lightDiffFn = \"max(0.0, dot(ldir, mv_nrm))\"sv;\n  }\n"
  "  } else { /* GX_DF_CLAMP, and gc2pc_chanfix: not a diffuse function */\n    lightDiffFn = \"max(0.0, dot(ldir, mv_nrm))\"sv;\n  }\n")
# A texture coordinate the TEV reads without a texgen for it (source still GX_MAX_TEXGENSRC, 21) stopped Metroid Prime with
# "unhandled tcg src 21".  It reached the renderer once while playing; the pipeline cache then kept that pipeline and the
# next start rebuilt it at once, so the game ran the first time and stopped at frame 1 on every start after that.  Such a
# coordinate is now (0, 0), as an unset texgen gives on the console.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "    } else\n      UNLIKELY FATAL(\"unhandled tcg src {}\", underlying(tcg.src));"
  "    } else { /* gc2pc_tcgsrc: no texgen for this coordinate */\n      vtxXfrAttrs += fmt::format(\"\\n    var tc{} = vec4f(0.0, 0.0, 1.0, 1.0);\", i);\n    }")

# F12 screenshots read the game's frame copy back from the GPU.  The renderer switched all readback off when MSAA is on
# ("[shot] readback unavailable"), because its EFB reader can't sample a multisampled target; frame copies are resolved
# to ordinary textures, so copy readback is kept with MSAA and only EFB reads are refused.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/readback/gpu.cpp"
  "  if (webgpu::g_graphicsConfig.msaaSamples > 1) {\n    Log.info(\"Asynchronous readback is unavailable with MSAA\");\n    return;\n  }"
  "  if (webgpu::g_graphicsConfig.msaaSamples > 1) { /* gc2pc_msaareadback */\n    Log.info(\"MSAA: copy readback only (EFB readback unavailable)\");\n    initialize_copy_pack();\n    g_gc2pcNoEfb = true;\n    set_supported(true);\n    return;\n  }")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/readback/gpu.cpp"
  "void initialize() {"
  "static bool g_gc2pcNoEfb = false; /* gc2pc_msaareadback */\nvoid initialize() {")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/readback/gpu.cpp"
  "  case JobKind::Efb:\n    encode_efb_gather(cmd, *job, scratch);"
  "  case JobKind::Efb:\n    if (g_gc2pcNoEfb) { fail_job(*job, \"EFB readback is unavailable with MSAA\"); return; } /* gc2pc_msaareadback */\n    encode_efb_gather(cmd, *job, scratch);")

# Frames a game writes into the XFB with the CPU (movie players that decode straight to YUV 4:2:2: Viewtiful Joe's
# HVQM4 intro) never pass through GXCopyDisp, so nothing reached the window and Windows called the game "not
# responding".  The runtime converts such an XFB and shows it as a full-window image; this adds a way to refill one
# imgui texture each frame instead of creating a new one.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/imgui.cpp"
  "  g_wgpuTextures.push_back(texture);\n  return reinterpret_cast<ImTextureID>(textureView.MoveToCHandle());"
  "  g_wgpuTextures.push_back(texture);\n  g_gc2pcTexByView[textureView.Get()] = texture; /* gc2pc_imgui_update */\n  return reinterpret_cast<ImTextureID>(textureView.MoveToCHandle());")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/imgui.cpp"
  "#include <vector>\n"
  "#include <vector>\n#include <unordered_map> /* gc2pc_imgui_update */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/imgui.cpp"
  "std::vector<wgpu::Texture> g_wgpuTextures;\n"
  "std::vector<wgpu::Texture> g_wgpuTextures;\nstd::unordered_map<WGPUTextureView, wgpu::Texture> g_gc2pcTexByView; /* gc2pc_imgui_update */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/imgui.cpp"
  "ImTextureID aurora_imgui_add_texture(uint32_t width, uint32_t height, const void* rgba8) {"
  "bool aurora_imgui_update_texture(ImTextureID id, uint32_t width, uint32_t height, const void* rgba8) { /* gc2pc_imgui_update */\n  const auto it = aurora::imgui::g_gc2pcTexByView.find(reinterpret_cast<WGPUTextureView>(id));\n  if (it == aurora::imgui::g_gc2pcTexByView.end()) return false;\n  const wgpu::Extent3D size{.width = width, .height = height, .depthOrArrayLayers = 1};\n  const uint32_t bpr = AURORA_ALIGN(width * 4, 256);\n  const wgpu::TexelCopyTextureInfo dst{.texture = it->second};\n  const wgpu::TexelCopyBufferLayout layout{.bytesPerRow = bpr, .rowsPerImage = height};\n  aurora::imgui::enqueue_texture_upload(aurora::imgui::create_texture_upload_buffer(width, height, static_cast<const uint8_t*>(rgba8), bpr), dst, layout, size);\n  return true;\n}\nImTextureID aurora_imgui_add_texture(uint32_t width, uint32_t height, const void* rgba8) {")

# Position/normal/texcoord component types 5-7 do not exist on the console (the hardware reads them as floats, as
# Dolphin does).  The renderer stopped on them: the shader generator read such a texcoord as a packed colour (a WGSL
# compile error, "no matching constructor for vec4<f32>(vec4<f32>, ...)") and the size table stopped with
# "Unsupported component type".  They are now read as 32-bit floats everywhere.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/attr_fmt.cpp"
  "    default:\n      Log.fatal(\"comp_type_size: Unsupported component type {}\", type);"
  "    default: /* gc2pc_badcomptype: invalid types read as floats */\n      return 4;")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.cpp"
  "        .compType = static_cast<u8>(attrFmt.type),"
  "        .compType = static_cast<u8>((i != GX_VA_CLR0 && i != GX_VA_CLR1 && attrFmt.type > GX_F32) ? GX_F32 : attrFmt.type), /* gc2pc_badcomptype */")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  case GX_RGBA8:\n    return fmt::format(\"unpack4x8unorm(load_u32_raw(&{}, {}))\", buf, offs);\n  default:\n    Log.fatal(\"fetch_attr: Unimplemented {}\", static_cast<GXCompType>(mapping.compType));"
  "  default: /* gc2pc_badcomptype: types 5-7 are read as floats */\n    return fmt::format(\"fetch_f32_{}(&{}, {}, {})\", mapping.cnt, buf, offs, le);")

# ---- the recompiled game (generated C; big) + host runtime: memory, CPU helpers, OS/VI/DVD/PAD/CARD layers ----
file(GLOB TTYD_FUNCS "${TTYD_GEN_DIR}/funcs_*.c")
# Generic robustness patches (all games):
#  * GX_CULL_ALL (cull mode 3) culls every triangle on hardware; Aurora aborted on it.  Drop those draws (lines/points stay).
#  * An unknown command byte in a display list / FIFO aborted the game.  Log it and skip the rest of that command list.
#  * Display lists may set vertex-array bases with raw CP register loads (0xA0-0xAF); Aurora ignored them.  Map the guest
#    physical address to host memory (gc2pc_guest_ptr in runtime/gx/gx_wrap.cpp).
set(_g_cpp "${aurora_SOURCE_DIR}/lib/gx/gx.cpp")
file(READ "${_g_cpp}" _g)
if (NOT _g MATCHES "gc2pc_cullall")
  string(REPLACE "    DEFAULT_FATAL(\"unsupported cull mode {}\", underlying(gx_cullMode));" "  default: /* gc2pc_cullall: GX_CULL_ALL draws are dropped before a pipeline is built */\n    break;" _g "${_g}")
  file(WRITE "${_g_cpp}" "${_g}")
endif ()
set(_cp2_cpp "${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp")
file(READ "${_cp2_cpp}" _cp2)
set(_cp2_orig "${_cp2}")
if (NOT _cp2 MATCHES "gc2pc_cullall")
  string(REPLACE "  const auto vertexData = reader.take(totalVtxBytes);\n  ttyd_scan_indices(vertexData.data(), vtxCount, vtxSize);"
                 "  const auto vertexData = reader.take(totalVtxBytes);\n  if (g_gxState.cullMode == GX_CULL_ALL && prim != GX_LINES && prim != GX_LINESTRIP && prim != GX_POINTS) return; /* gc2pc_cullall */\n  ttyd_scan_indices(vertexData.data(), vtxCount, vtxSize);" _cp2 "${_cp2}")
  if (NOT _cp2 MATCHES "gc2pc_cullall")
    message(WARNING "gc2pc: could not patch command_processor.cpp (cull all)")
  endif ()
endif ()
if (NOT _cp2 MATCHES "gc2pc_badop")
  string(REPLACE "      if (cmd >= 0x80) {\n        handle_draw(cmd, reader);\n      } else {"
                 "      if (cmd >= 0x80 && cmd < 0xC0) {\n        handle_draw(cmd, reader);\n      } else if (true) { /* gc2pc_badop */\n        static unsigned nbad = 0;\n        if (nbad++ < 20) Log.error(\"command_processor: unknown opcode 0x{:02X} at pos {} of {}: rest of this command list skipped\", cmd, reader.offset() - 1, size);\n        return {static_cast<u32>(size), false};\n      } else {" _cp2 "${_cp2}")
  if (NOT _cp2 MATCHES "gc2pc_badop")
    message(WARNING "gc2pc: could not patch command_processor.cpp (unknown opcode)")
  endif ()
endif ()
# a draw whose vertex data runs past the end of its command list (Shadow the Hedgehog, right before gameplay): skip the
# rest of that list instead of closing the game
if (NOT _cp2 MATCHES "gc2pc_overrun")
  string(REPLACE "    UNLIKELY { handle_draw_overrun(totalVtxBytes, reader); }"
                 "    UNLIKELY { static unsigned nov = 0; if (nov++ < 20) Log.error(\"draw vertex data overrun: need {} bytes at pos {}, have {}: rest of this command list skipped\", totalVtxBytes, reader.offset(), reader.remaining()); (void)reader.take(reader.remaining()); return; } /* gc2pc_overrun */" _cp2 "${_cp2}")
  if (NOT _cp2 MATCHES "gc2pc_overrun")
    message(WARNING "gc2pc: could not patch command_processor.cpp (vertex overrun)")
  endif ()
endif ()
# gc2pc_quads2: opcode 0x88 is the console's second quads primitive (Dolphin: GX_DRAW_QUADS_2); draw it as quads
if (NOT _cp2 MATCHES "gc2pc_quads2")
  string(REPLACE "        handle_draw(cmd, reader);\n      } else if (true) { /* gc2pc_badop */"
                 "        handle_draw(((cmd & 0xF8) == 0x88) ? static_cast<u8>((cmd & 7) | 0x80) : cmd, reader); /* gc2pc_quads2 */\n      } else if (true) { /* gc2pc_badop */" _cp2 "${_cp2}")
  if (NOT _cp2 MATCHES "gc2pc_quads2")
    message(WARNING "gc2pc: could not patch command_processor.cpp (quads2)")
  endif ()
endif ()
# gc2pc_cmdring: when the renderer meets a command it cannot decode ("unknown opcode ... rest of this command list skipped"), also
# say what led there: a hex dump around the bad byte and the last 16 commands with their positions.  A command stream that is out
# of step starts with an earlier command whose length was wrong (Luigi's Mansion: an XF matrix load one word short because a
# float store of the game's J3D matrix copy went to RAM instead of the FIFO).
if (NOT _cp2 MATCHES "gc2pc_cmdring")
  string(REPLACE "  while (!reader.empty()) {\n    const u8 cmd = reader.read<u8>();\n    u8 opcode = cmd & CP_OPCODE_MASK;\n"
                 "  static thread_local struct { u32 pos; u8 cmd; } sLast[16]; static thread_local unsigned sLastN;\n  while (!reader.empty()) {\n    sLast[sLastN++ & 15] = {static_cast<u32>(reader.offset()), data[reader.offset()]}; /* gc2pc_cmdring */\n    const u8 cmd = reader.read<u8>();\n    u8 opcode = cmd & CP_OPCODE_MASK;\n" _cp2 "${_cp2}")
  string(REPLACE "rest of this command list skipped\", cmd, reader.offset() - 1, size);\n        return {static_cast<u32>(size), false};"
                 "rest of this command list skipped\", cmd, reader.offset() - 1, size);\n        if (nbad <= 3) { std::string h; const size_t pp = reader.offset() - 1; const size_t a0 = pp > 96 ? pp - 96 : 0; for (size_t i = a0; i < pp + 16 && i < size; i++) h += (i == pp) ? fmt::format(\"[{:02x}]\", data[i]) : fmt::format(\" {:02x}\", data[i]);\n          Log.error(\"  bytes {}..: {}\", a0, h); std::string r; for (unsigned k = 0; k < 16 && k < sLastN; k++) { auto& e = sLast[(sLastN - 1 - k) & 15]; r += fmt::format(\" {:02x}@{}\", e.cmd, e.pos); } Log.error(\"  last commands (newest first):{}\", r); }\n        return {static_cast<u32>(size), false};" _cp2 "${_cp2}")
  if (NOT _cp2 MATCHES "gc2pc_cmdring")
    message(WARNING "gc2pc: could not patch command_processor.cpp (command ring)")
  endif ()
endif ()
# T63: an XF register load longer than what is left of its command list (a garbage header: the stream is out of step) closed
# the game with "Reader overrun" (Crash Tag Team Racing, Fairly OddParents, NFL Blitz 2003, WarioWare).  The rest of that list
# is skipped and reported instead, with the recent commands, as for an unknown opcode.  Same for a nested display-list call.
if (NOT _cp2 MATCHES "gc2pc_xfoverrun")
  string(REPLACE "      const u16 addr = header & 0xFFFF;\n      handle_xf(addr, reader.take(count * sizeof(u32)));"
                 "      const u16 addr = header & 0xFFFF;\n      if (reader.remaining() < count * sizeof(u32)) { /* gc2pc_xfoverrun */\n        static unsigned nxo = 0;\n        if (nxo++ < 20) { Log.error(\"XF load of {} words at pos {} runs past the end of its command list ({} bytes left): rest of this command list skipped\", count, reader.offset(), reader.remaining());\n          std::string r; for (unsigned k = 0; k < 16 && k < sLastN; k++) { auto& e = sLast[(sLastN - 1 - k) & 15]; r += fmt::format(\" {:02x}@{}\", e.cmd, e.pos); } Log.error(\"  last commands (newest first):{}\", r); }\n        return {static_cast<u32>(size), false};\n      }\n      handle_xf(addr, reader.take(count * sizeof(u32)));" _cp2 "${_cp2}")
  string(REPLACE "      Log.warn(\"Ignoring nested GX_CMD_CALL_DL\");\n      reader.skip(8);"
                 "      Log.warn(\"Ignoring nested GX_CMD_CALL_DL\");\n      if (reader.remaining() < 8) { return {static_cast<u32>(size), false}; } /* gc2pc_xfoverrun */\n      reader.skip(8);" _cp2 "${_cp2}")
  if (NOT _cp2 MATCHES "gc2pc_xfoverrun")
    message(WARNING "gc2pc: could not patch command_processor.cpp (XF load overrun)")
  endif ()
endif ()
# (63c's first version used ByteReader::can_read, which is private: copies already patched with it are corrected here)
string(REPLACE "if (!reader.can_read(count * sizeof(u32))) { /* gc2pc_xfoverrun */" "if (reader.remaining() < count * sizeof(u32)) { /* gc2pc_xfoverrun */" _cp2 "${_cp2}")
string(REPLACE "if (!reader.can_read(8)) { return" "if (reader.remaining() < 8) { return" _cp2 "${_cp2}")
# T64: a display-list call inside a block of commands the renderer is already running was ignored ("Ignoring nested
# GX_CMD_CALL_DL").  A game that writes its GPU commands into its own FIFO (Pokemon XD: thousands of times per run) calls
# display lists from there, which the console runs; most of XD's battle and menu interface was missing or wrong.  The
# called list is now run from guest memory (at most 4 levels deep).  The (63c) overrun guard on that case is kept.
if (NOT _cp2 MATCHES "gc2pc_nestdl")
  string(REPLACE "      Log.warn(\"Ignoring nested GX_CMD_CALL_DL\");\n      if (reader.remaining() < 8) { return {static_cast<u32>(size), false}; } /* gc2pc_xfoverrun */\n      reader.skip(8);"
                 "      if (reader.remaining() < 8) { return {static_cast<u32>(size), false}; } /* gc2pc_xfoverrun */\n      { /* gc2pc_nestdl */\n        const u32 dlAddr = reader.read<u32>();\n        const u32 dlSize = reader.read<u32>();\n        static int sDlDepth = 0;\n        unsigned int avail = 0;\n        const void* p = gc2pc_guest_ptr(dlAddr, &avail);\n        if (p != nullptr && dlSize != 0 && dlSize <= avail && dlSize <= 0x400000u && sDlDepth < 4) {\n          ++sDlDepth;\n          (void)process(static_cast<const u8*>(p), dlSize);\n          --sDlDepth;\n        } else {\n          static unsigned nbad = 0;\n          if (nbad++ < 10) Log.warn(\"display-list call to {:08x} ({} bytes) inside a command list skipped (depth {})\", dlAddr, dlSize, sDlDepth);\n        }\n      }" _cp2 "${_cp2}")
  if (NOT _cp2 MATCHES "gc2pc_nestdl")
    message(WARNING "gc2pc: could not patch command_processor.cpp (nested display-list call)")
  else ()
    string(REPLACE "ProcessResult process(const u8* data, u32 size) noexcept {" "extern \"C\" const void* gc2pc_guest_ptr(unsigned int addr, unsigned int* avail); /* gc2pc_nestdl */\nProcessResult process(const u8* data, u32 size) noexcept {" _cp2 "${_cp2}")
  endif ()
endif ()
# written only when a patch above changed it: rewriting it on every configure gave it a new date, and the renderer's
# command processor (and everything that links it) was compiled again on every "Convert again" of every game
if (NOT _cp2 STREQUAL _cp2_orig)
  file(WRITE "${_cp2_cpp}" "${_cp2}")
endif ()
# T97: a command list the renderer cannot decode is written to badlist_N.bin (first 3), with where it lives (game memory = a display list
# the game built, at that address; host buffer = the stream the runtime sent) and the game's last GX calls (NBA Street V3: float vertices
# without their draw header; the place they come from is not known yet).  Own marker.
file(READ "${_cp2_cpp}" _cpb)
if (NOT _cpb MATCHES "gc2pc_badlist")
  string(REPLACE "        if (nbad++ < 20) Log.error(\"command_processor: unknown opcode"
                 "        gc2pc_badlist(data, size, static_cast<u32>(reader.offset() - 1)); /* gc2pc_badlist */\n        if (nbad++ < 20) Log.error(\"command_processor: unknown opcode" _cpb "${_cpb}")
  string(REPLACE "ProcessResult process(const u8* data, u32 size) noexcept {"
                 "extern \"C\" void gc2pc_badlist(const unsigned char* data, unsigned int size, unsigned int pos);\nProcessResult process(const u8* data, u32 size) noexcept {" _cpb "${_cpb}")
  if (NOT _cpb MATCHES "gc2pc_badlist\\(data")
    message(WARNING "gc2pc: could not patch command_processor.cpp (bad command list dump)")
  endif ()
  file(WRITE "${_cp2_cpp}" "${_cpb}")
endif ()
# gc2pc copy alias (GX_AURORA subcommand 0x7E01: u64 src, u64 dst): `dst` shows the GPU copy made for `src` (a game
# duplicated an EFB-copy buffer with memcpy, see HLE(memcpy) in runtime/gx/gx_wrap.cpp); src = 0 removes the alias.
# indexed XF loads (GXLoadPosMtxIndx / GXLoadLightObjIndx ...) from an array the game never mapped, or past its end:
# skip that load instead of aborting the whole game (one bad matrix or light for a frame).
# A draw whose vertex format lacks an attribute the shader reads (position, texcoords): use zeros instead of aborting.
# Such a pipeline is also saved in the pipeline cache, so an abort here repeated on every launch.
set(_sh_cpp "${aurora_SOURCE_DIR}/lib/gx/shader.cpp")
file(READ "${_sh_cpp}" _sh)
if (NOT _sh MATCHES "gc2pc_vtxattr")
  string(REPLACE "    UNLIKELY FATAL(\"unmapped vtx attr {}\", underlying(attr));"
"    /* gc2pc_vtxattr */\n    if (attr == GX_VA_POS) return \"vec3f(0.0, 0.0, 0.0)\"s;\n    if (attr >= GX_VA_TEX0 && attr <= GX_VA_TEX7) return \"vec2f(0.0, 0.0)\"s;\n    if (attr >= GX_VA_TEX0MTXIDX && attr <= GX_VA_TEX7MTXIDX) return \"0u\"s;\n    UNLIKELY FATAL(\"unmapped vtx attr {}\", underlying(attr));" _sh "${_sh}")
  if (NOT _sh MATCHES "gc2pc_vtxattr")
    message(WARNING "gc2pc: could not patch shader.cpp (unmapped vertex attribute)")
  endif ()
  file(WRITE "${_sh_cpp}" "${_sh}")
endif ()
file(READ "${_cp2_cpp}" _cpx)
if (NOT _cpx MATCHES "gc2pc_xfidx")
  string(REPLACE "      AURORA_ASSERT(array.data != nullptr, \"indexed XF load from unmapped array {}\", arrayType);"
"      if (array.data == nullptr || srcOffset > array.size || srcSize > array.size - srcOffset) { /* gc2pc_xfidx */\n        static unsigned nbad = 0;\n        if (nbad++ < 10) Log.warn(\"indexed XF load from array {} skipped: offset={} size={} array size={} mapped={}\", arrayType, srcOffset, srcSize, array.size, array.data != nullptr);\n        break;\n      }\n      AURORA_ASSERT(array.data != nullptr, \"indexed XF load from unmapped array {}\", arrayType);" _cpx "${_cpx}")
  if (NOT _cpx MATCHES "gc2pc_xfidx")
    message(WARNING "gc2pc: could not patch command_processor.cpp (indexed XF load)")
  endif ()
  file(WRITE "${_cp2_cpp}" "${_cpx}")
endif ()
file(READ "${_cp2_cpp}" _cp3)
if (NOT _cp3 MATCHES "gc2pc_copyalias")
  string(REPLACE "  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {"
"  } else if (subCmd == 0x7E01) { /* gc2pc_copyalias */\n    const auto aliasSrc = reinterpret_cast<const void*>(reader.read<u64>());\n    const auto aliasDst = reinterpret_cast<const void*>(reader.read<u64>());\n    const auto it = aliasSrc != nullptr ? g_gxState.copyTextures.find(aliasSrc) : g_gxState.copyTextures.end();\n    if (it != g_gxState.copyTextures.end()) {\n      const auto ref = it->second;\n      g_gxState.copyTextures[aliasDst] = ref;\n    } else {\n      g_gxState.copyTextures.erase(aliasDst);\n    }\n    g_gxState.dirty |= DirtyTextures;\n  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {" _cp3 "${_cp3}")
  if (NOT _cp3 MATCHES "gc2pc_copyalias")
    message(WARNING "gc2pc: could not patch command_processor.cpp (copy alias)")
  endif ()
  file(WRITE "${_cp2_cpp}" "${_cp3}")
endif ()
set(_rg_cpp "${aurora_SOURCE_DIR}/lib/gx/regs.cpp")
file(READ "${_rg_cpp}" _rg)
if (NOT _rg MATCHES "gc2pc_bboxbp")   # GXClearBoundingBox arrives as the PE bbox register writes (BP 0x55/0x56): arm the box there
  string(REPLACE "constexpr auto kBpRegs = [] {" "extern \"C\" void gc2pc_bbox_clear(void);\nvoid bp_bbox_clear(u8, u32) noexcept { gc2pc_bbox_clear(); } /* gc2pc_bboxbp */\nconstexpr auto kBpRegs = [] {" _rg "${_rg}")
  string(REPLACE "  regs[0x59] = {bp_scissor};" "  regs[0x59] = {bp_scissor};\n  regs[0x55] = {bp_bbox_clear, 0, /* alwaysHandle */ true};" _rg "${_rg}")
  if (NOT _rg MATCHES "regs\\[0x55\\]")
    message(WARNING "gc2pc: could not patch regs.cpp (bounding box)")
  endif ()
  file(WRITE "${_rg_cpp}" "${_rg}")
endif ()
if (NOT _rg MATCHES "gc2pc_arraybase")
  string(REPLACE "void cp_arraybase_unsupported(u8, u32) noexcept {\n  Log.error(\"CP_REG_ARRAYBASE_ID is not supported. Use GX_AURORA_LOAD_ARRAYBASE instead.\");\n}"
"extern \"C\" const void* gc2pc_guest_ptr(unsigned int addr, unsigned int* avail);\nvoid cp_arraybase_unsupported(u8 addr, u32 value) noexcept { /* gc2pc_arraybase */\n  unsigned int avail = 0;\n  const void* p = gc2pc_guest_ptr(value, &avail);\n  const u32 attrIdx = addr - 0xA0 + GX_VA_POS;\n  if (attrIdx >= GX_VA_MAX_ATTR || p == nullptr) return;\n  auto& array = g_gxState.arrays[attrIdx];\n  if (array.data != p || array.size != avail || array.le) {\n    if (array.le) g_gxState.dirty |= DirtyPipeline;\n    array.data = const_cast<void*>(p);\n    array.size = avail;\n    array.le = false;\n    array.cachedRange = {};\n    g_gxState.dirty |= DirtyImmediates;\n  }\n}" _rg "${_rg}")
  if (NOT _rg MATCHES "gc2pc_arraybase")
    message(WARNING "gc2pc: could not patch regs.cpp (array base)")
  endif ()
  file(WRITE "${_rg_cpp}" "${_rg}")
endif ()
if (NOT _rg MATCHES "gc2pc_rawdisp")   # a display copy written as raw BP registers (the game's own, unnamed GXCopyDisp): a frame is finished
  string(REPLACE "    Log.warn(\"STUB: display copy is not implemented\");" "    gc2pc_raw_copydisp(clear ? 1 : 0); /* gc2pc_rawdisp */" _rg "${_rg}")
  string(REPLACE "void bp_efb_copy(u8, u32 value) noexcept {" "extern \"C\" void gc2pc_raw_copydisp(int clear);\nvoid bp_efb_copy(u8, u32 value) noexcept {" _rg "${_rg}")
  if (NOT _rg MATCHES "gc2pc_rawdisp")
    message(WARNING "gc2pc: could not patch regs.cpp (raw display copy)")
  endif ()
  file(WRITE "${_rg_cpp}" "${_rg}")
endif ()
if (NOT _rg MATCHES "gc2pc_petoken")   # T90: the PE token / draw-done register writes, reported when the command thread (the "GPU") reaches them
  string(REPLACE "constexpr auto kBpRegs = [] {" "extern \"C\" void gc2pc_gpu_pe(unsigned int reg, unsigned int value);\nvoid bp_pe_token(u8 reg, u32 value) noexcept { gc2pc_gpu_pe(reg, value); } /* gc2pc_petoken */\nconstexpr auto kBpRegs = [] {" _rg "${_rg}")
  string(REPLACE "  regs[0x52] = {bp_efb_copy, 0, /* alwaysHandle */ true};" "  regs[0x52] = {bp_efb_copy, 0, /* alwaysHandle */ true};\n  regs[0x45] = {bp_pe_token, 0, /* alwaysHandle */ true};\n  regs[0x47] = {bp_pe_token, 0, /* alwaysHandle */ true};\n  regs[0x48] = {bp_pe_token, 0, /* alwaysHandle */ true};" _rg "${_rg}")
  if (NOT _rg MATCHES "regs\\[0x48\\]")
    message(WARNING "gc2pc: could not patch regs.cpp (PE token)")
  endif ()
  file(WRITE "${_rg_cpp}" "${_rg}")
endif ()

# Textures the game has stopped using are released after 2 s instead of 10 s (games that rebuild textures every
# frame otherwise hold gigabytes of video memory: Mario Strikers ran a 16 GB card out of memory).
set(_tx_hpp "${aurora_SOURCE_DIR}/lib/gx/texture.hpp")
if (EXISTS "${_tx_hpp}")
  file(READ "${_tx_hpp}" _tx)
  if (NOT _tx MATCHES "gc2pc_idle")
    string(REPLACE "constexpr uint64_t ObjectCacheIdleFrames = 600;" "constexpr uint64_t ObjectCacheIdleFrames = 120; /* gc2pc_idle */" _tx "${_tx}")
    if (NOT _tx MATCHES "gc2pc_idle")
      message(WARNING "gc2pc: could not patch texture.hpp (idle frames)")
    endif ()
    file(WRITE "${_tx_hpp}" "${_tx}")
  endif ()
endif ()

# T99k gc2pc_rtexgen: the widescreen correction for draws that read an EFB copy of the widened picture is made by the renderer
# when it packs each draw's matrices (runtime/patches/rtexgen.inc), so matrices that display lists load are corrected too
# (Super Mario Sunshine: squeezed copies of the scene in its haze / water panels).  Extension commands 0x7E05 (factor) and 0x7E06
# (an EFB copy was made, drawn widened or not) come from runtime/gx/gx_wrap.cpp; a draw that reads a copy the renderer no longer
# has is reported from the texture binding.  Own marker in each file; all replacements of a file or none.
# GC2PC_NO_RTEXGENFIX=1 at run time = the host's tex_sync, as before T99k.
set(_rtg_si "${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp")
file(READ "${_rtg_si}" _rtg)
if (NOT _rtg MATCHES "gc2pc_rtexgen")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/rtexgen.inc" _rtgi)
  set(_rtgn "${_rtg}")
  string(REPLACE "#include <cmath>\n" "#include <cmath>\n#include <array>\n#include <cstdlib>\n#include <unordered_map> /* gc2pc_rtexgen */\n" _rtgn "${_rtgn}")
  string(REPLACE "static void fill_uniform(ByteBuffer& buf, const ShaderInfo& info) noexcept {\n"
                 "${_rtgi}\nstatic void fill_uniform(ByteBuffer& buf, const ShaderInfo& info) noexcept {\n  gc2pc_rtexgen_prepare(info); /* gc2pc_rtexgen */\n" _rtgn "${_rtgn}")
  string(REPLACE "    buf.append(g_gxState.texMtxs[i]);\n" "    buf.append(s_gc2pcTex[i]); /* gc2pc_rtexgen */\n" _rtgn "${_rtgn}")
  string(REPLACE "      buf.append(g_gxState.ptTexMtxs[i]);\n" "      buf.append(s_gc2pcPt[i]); /* gc2pc_rtexgen */\n" _rtgn "${_rtgn}")
  string(REGEX MATCHALL "/\\* gc2pc_rtexgen \\*/" _rtgm "${_rtgn}")
  list(LENGTH _rtgm _rtgc)
  if (NOT _rtgc EQUAL 4 OR NOT _rtgn MATCHES "static void gc2pc_rtexgen_prepare")
    message(WARNING "gc2pc: could not patch shader_info.cpp (widescreen correction of copy lookups): left unchanged")
  else ()
    file(WRITE "${_rtg_si}" "${_rtgn}")
  endif ()
endif ()
set(_rtg_cp "${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp")
file(READ "${_rtg_cp}" _rtg)
if (NOT _rtg MATCHES "gc2pc_rtexgen")
  set(_rtgn "${_rtg}")
  string(REPLACE "  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {"
"  } else if (subCmd == 0x7E05) { /* gc2pc_rtexgen: widescreen factor for copy lookups (16.16) */\n    gc2pc_rtexgen_factor(static_cast<float>(reader.read<u32>()) / 65536.f);\n  } else if (subCmd == 0x7E06) { /* gc2pc_rtexgen: an EFB copy was made at dest (drawn widened or not) */\n    const auto rtgDest = reinterpret_cast<const void*>(reader.read<u64>());\n    const u8 rtgWide = reader.read<u8>();\n    gc2pc_rtexgen_copy(rtgDest, rtgWide);\n  } else if (subCmd == GX_AURORA_LOAD_TEXOBJ) {" _rtgn "${_rtgn}")
  string(REPLACE "      g_gxState.copyTextures[aliasDst] = ref;\n" "      g_gxState.copyTextures[aliasDst] = ref;\n      gc2pc_rtexgen_alias(aliasSrc, aliasDst); /* gc2pc_rtexgen */\n" _rtgn "${_rtgn}")
  string(REGEX MATCHALL "/\\* gc2pc_rtexgen[ :*]" _rtgm "${_rtgn}")
  list(LENGTH _rtgm _rtgc)
  if (NOT _rtgc EQUAL 3)
    message(WARNING "gc2pc: could not patch command_processor.cpp (widescreen correction of copy lookups): left unchanged")
  else ()
    file(WRITE "${_rtg_cp}" "extern \"C\" void gc2pc_rtexgen_factor(float f) noexcept; /* gc2pc_rtexgen */\nextern \"C\" void gc2pc_rtexgen_copy(const void* dest, int wide) noexcept;\nextern \"C\" void gc2pc_rtexgen_alias(const void* src, const void* dst) noexcept;\n${_rtgn}")
  endif ()
endif ()
set(_rtg_tx "${aurora_SOURCE_DIR}/lib/gx/texture.cpp")
file(READ "${_rtg_tx}" _rtg)
if (NOT _rtg MATCHES "gc2pc_rtexgen")
  set(_rtgn "${_rtg}")
  string(REPLACE "    } else if (copyRef != nullptr) {\n      handle = copyRef->handle;\n    } else if (obj.has_data()) {\n      handle = texture::resolve_static_texture(obj);\n"
                 "    } else if (copyRef != nullptr) {\n      handle = copyRef->handle;\n    } else if (obj.has_data()) {\n      gc2pc_rtexgen_missing(obj.data, obj.width(), obj.height(), obj.format()); /* gc2pc_rtexgen */\n      handle = texture::resolve_static_texture(obj);\n" _rtgn "${_rtgn}")
  if (NOT _rtgn MATCHES "gc2pc_rtexgen")
    message(WARNING "gc2pc: could not patch texture.cpp (report of a copy the renderer no longer has): left unchanged")
  else ()
    file(WRITE "${_rtg_tx}" "extern \"C\" void gc2pc_rtexgen_missing(const void* p, unsigned w, unsigned h, unsigned fmt) noexcept; /* gc2pc_rtexgen */\n${_rtgn}")
  endif ()
endif ()

# T99z (Sonic Riders' ghosting): an EFB copy is written at its own size (half size with the box filter) into the top-left corner
# of its texture, as on the console; GXSetTexCopyDst's size is only the row length.  The renderer stretched a smaller copy over the
# whole texture, so a game reading only the copied corner saw a magnified copy (Sonic Riders' speed blur put a second, bigger picture
# beside the first, and at 48:9 the right screen showed the middle one).  The widescreen lookup correction (rtexgen) now squeezes
# about the copy's own centre.  GC2PC_NO_COPYFIT=1: stretched as before (the rtexgen centre is then 0.5 as before).
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "    GXPixelFmt pixelFormat = GX_PF_RGB8_Z24;\n"
  "    GXPixelFmt pixelFormat = GX_PF_RGB8_Z24;\n    float gc2pcFracS = 1.f, gc2pcFracT = 1.f; /* gc2pc_copyfit: part of the texture the copy fills (from the top-left) */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "  bool texCopyDstWide = false;\n"
  "  bool texCopyDstWide = false;\n  bool gc2pcCopyMip = false; /* gc2pc_copyfit: GXSetTexCopyDst box filter (half size) */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "    reader.skip(1); // mipmap is not implemented, but remains part of the command payload\n"
  "    g_gxState.gc2pcCopyMip = reader.read<u8>() != 0; /* gc2pc_copyfit */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/frame_packet.hpp"
  "  Range resolveUniformRange;\n"
  "  Range resolveUniformRange;\n  uint32_t gc2pcResolveW = 0, gc2pcResolveH = 0; /* gc2pc_copyfit: 0 = the copy fills the whole texture */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/tex_copy_conv.hpp"
  "  SampleFilter sampleFilter = SampleFilter::Nearest;\n};"
  "  SampleFilter sampleFilter = SampleFilter::Nearest;\n  uint32_t gc2pcW = 0, gc2pcH = 0; /* gc2pc_copyfit: write only this top-left part of dst (0 = all) */\n};")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/tex_copy_conv.cpp"
  "      .timestampWrites = webgpu::gpu_prof::pass_writes(\"EFB copy convert\"),\n  };\n  const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);\n  pass.SetPipeline(pipeline);\n  pass.SetBindGroup(0, bindGroup);\n"
  "      .timestampWrites = webgpu::gpu_prof::pass_writes(\"EFB copy convert\"),\n  };\n  const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);\n  pass.SetPipeline(pipeline);\n  pass.SetBindGroup(0, bindGroup);\n  if (req.gc2pcW != 0 && req.gc2pcH != 0) { /* gc2pc_copyfit */\n    pass.SetViewport(0.f, 0.f, static_cast<float>(req.gc2pcW), static_cast<float>(req.gc2pcH), 0.f, 1.f);\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/encoding.cpp"
  "    const bool needsScaling = dstSize.width != static_cast<uint32_t>(passInfo.resolveRect.width) ||\n                              dstSize.height != static_cast<uint32_t>(passInfo.resolveRect.height);\n"
  "    const uint32_t gc2pcCw = passInfo.gc2pcResolveW != 0 ? passInfo.gc2pcResolveW : dstSize.width; /* gc2pc_copyfit */\n    const uint32_t gc2pcCh = passInfo.gc2pcResolveH != 0 ? passInfo.gc2pcResolveH : dstSize.height;\n    const bool needsScaling = gc2pcCw != static_cast<uint32_t>(passInfo.resolveRect.width) ||\n                              gc2pcCh != static_cast<uint32_t>(passInfo.resolveRect.height);\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/encoding.cpp"
  "        .sampleFilter = needsScaling ? tex_copy_conv::SampleFilter::Linear : tex_copy_conv::SampleFilter::Nearest,\n    };"
  "        .sampleFilter = needsScaling ? tex_copy_conv::SampleFilter::Linear : tex_copy_conv::SampleFilter::Nearest,\n        .gc2pcW = passInfo.gc2pcResolveW, /* gc2pc_copyfit */\n        .gc2pcH = passInfo.gc2pcResolveH,\n    };")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.cpp"
  "void resolve_pass_into(TextureHandle texture, ClipRect rect,"
  "uint32_t gc2pcNextResolveW = 0, gc2pcNextResolveH = 0; /* gc2pc_copyfit: set by copy_tex for the next resolve */\nvoid resolve_pass_into(TextureHandle texture, ClipRect rect,")
# T99z19 gc2pc_drawnoframe (same case): a draw the renderer's command thread meets while no frame is being recorded is dropped (logged)
# instead of reading the render passes of a frame that does not exist.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.hpp"
  "Range push_verts(const uint8_t* data, size_t length, size_t alignment);\n"
  "Range push_verts(const uint8_t* data, size_t length, size_t alignment);\nbool gc2pc_recording_active() noexcept; /* gc2pc_drawnoframe */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.cpp"
  "Range push_verts(const uint8_t* data, size_t length, size_t alignment) {\n"
  "bool gc2pc_recording_active() noexcept { return g_recorder.active(); } /* gc2pc_drawnoframe */\nRange push_verts(const uint8_t* data, size_t length, size_t alignment) {\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "                         u32 numIndices) noexcept {\n  auto& state = g_gxState;\n  auto& cache = sDrawCache;\n"
  "                         u32 numIndices) noexcept {\n  if (!gfx::gc2pc_recording_active()) { static unsigned gc2pcNf = 0; if (gc2pcNf++ < 5) Log.warn(\"gc2pc_drawnoframe: a draw arrived while no frame is recorded: dropped\"); return; } /* gc2pc_drawnoframe */\n  auto& state = g_gxState;\n  auto& cache = sDrawCache;\n")
# T99z22 gc2pc_rawcopytex (Test 149, Mario Power Tennis: TV-static noise during menu transitions).  A texture copy a game sets up
# with raw register writes (its own GX code) took its destination, size and format from the last side command of the renderer's
# GXCopyTex; BP 0x49/0x4A/0x4B/0x4D were ignored.  Raw writes to them now mark the next copy as raw (a side command clears the mark)
# and the copy takes everything from the registers.  Each raw copy is reported to the runtime (gc2pc_rawcopy_note, gx_wrap.cpp),
# which writes its texels to game memory like the SDK path's copies.  GC2PC_NO_RAWCOPYTEX=1 / GC2PC_NO_RAWCOPYRAM=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "// EFB copy trigger (0x52)\nextern \"C\" void gc2pc_raw_copydisp(int clear);\nvoid bp_efb_copy(u8, u32 value) noexcept {\n  const bool clear = reg_get(value, 1, 11) != 0;\n  if (reg_get(value, 1, 14) != 0) {\n    gc2pc_raw_copydisp(clear ? 1 : 0); /* gc2pc_rawdisp */\n  } else {\n    copy_tex(g_gxState.texCopyDest, clear);\n  }\n}\n\n"
  "// EFB copy trigger (0x52)\nextern \"C\" void gc2pc_raw_copydisp(int clear);\n/* gc2pc_rawcopytex: a texture copy the game set up with raw register writes (its own GX code: Mario Power Tennis, Mario Golf).\n * The renderer's own GXSetTexCopySrc / GXSetTexCopyDst / GXCopyTex send side commands with the rectangle, size, format and host\n * destination; raw writes to BP 0x49 (source corner), 0x4A (source size), 0x4B (destination address) and 0x4D (row length) were\n * ignored, so such a copy went to whatever destination the last side command named, with its size and format.  Now raw writes\n * to those registers mark the next copy as raw (a side command clears the mark), and the copy takes everything from the\n * registers and the copy command itself, as the hardware does.  GC2PC_NO_RAWCOPYTEX=1: as before. */\nextern \"C\" const void* gc2pc_guest_ptr(unsigned int addr, unsigned int* avail);\nextern \"C\" int gc2pc_rawcopy_pending;\nint gc2pc_rawcopy_pending = 0;\nextern \"C\" void gc2pc_rawcopy_note(unsigned addr, unsigned width, unsigned height, unsigned fmt, int mip);\nvoid bp_copy_reg(u8, u32) noexcept { gc2pc_rawcopy_pending = 1; }\nstatic bool gc2pc_rawcopy_apply(u32 value) noexcept {\n  static int off = -1;\n  if (off < 0) off = std::getenv(\"GC2PC_NO_RAWCOPYTEX\") != nullptr ? 1 : 0;\n  if (off || !gc2pc_rawcopy_pending) return false;\n  const auto& cache = g_gxState.bpRegCache;\n  const u32 src0 = cache[0x49], src1 = cache[0x4A], dst = cache[0x4B], stride = cache[0x4D];\n  const u32 addr = (dst & 0x1fffffu) << 5;\n  if (addr == 0) return false;\n  const void* p = gc2pc_guest_ptr(addr, nullptr);\n  if (p == nullptr) return false;\n  const s32 left = static_cast<s32>(src0 & 0x3ffu), top = static_cast<s32>((src0 >> 10) & 0x3ffu);\n  const s32 w = static_cast<s32>(src1 & 0x3ffu) + 1, h = static_cast<s32>((src1 >> 10) & 0x3ffu) + 1;\n  const u32 tpf = (value >> 3) & 0xfu;\n  const u32 rf = (tpf >> 1) + ((tpf & 1u) << 3);   /* the hardware's real copy format */\n  const bool intensity = ((value >> 15) & 1u) != 0;\n  const bool mip = ((value >> 9) & 1u) != 0;\n  u32 fmt;\n  if (g_gxState.pixelFmt == GX_PF_Z24) {\n    fmt = (rf == 1 || rf == 3 || rf == 6) ? (0x10u | rf) : (0x30u | rf);   /* Z8 Z16 Z24X8 / Z4 Z8M Z8L Z16L */\n  } else if (rf == 4 || rf == 5 || rf == 6) {\n    fmt = rf;   /* RGB565 RGB5A3 RGBA8 */\n  } else if (intensity && rf <= 3) {\n    fmt = rf;   /* I4 I8 IA4 IA8 */\n  } else if (intensity && rf == 8) {\n    fmt = GX_TF_I8;\n  } else {\n    fmt = 0x20u | rf;   /* R4 RA4 RA8 A8 R8 G8 B8 RG8 GB8 */\n  }\n  /* the row length in tiles (two cache lines per tile row for RGBA8 / Z24X8) gives the texture's width */\n  const u32 tw = (fmt == GX_TF_I4 || fmt == GX_CTF_R4 || fmt == GX_CTF_Z4) ? 8u : ((fmt == GX_TF_I8 || fmt == GX_TF_IA4 || fmt == GX_CTF_RA4 ||\n                 fmt == GX_CTF_A8 || fmt == GX_CTF_R8 || fmt == GX_CTF_G8 || fmt == GX_CTF_B8 || fmt == GX_TF_Z8 || fmt == GX_CTF_Z8M || fmt == GX_CTF_Z8L) ? 8u : 4u);\n  const u32 lines = stride & 0x3ffu;\n  const u32 per = (fmt == GX_TF_RGBA8 || fmt == GX_TF_Z24X8) ? 2u : 1u;\n  u32 dw = lines ? (lines / per) * tw : static_cast<u32>(mip ? w / 2 : w);\n  u32 dh = static_cast<u32>(mip ? h / 2 : h);\n  if (dw == 0) dw = 1;\n  if (dh == 0) dh = 1;\n  g_gxState.texCopySrc = {left, top, w, h};\n  g_gxState.texCopyDstWidth = dw;\n  g_gxState.texCopyDstHeight = dh;\n  g_gxState.texCopyFmt = static_cast<GXTexFmt>(fmt);\n  g_gxState.gc2pcCopyMip = mip;\n  g_gxState.texCopyDstWide = true;\n  g_gxState.texCopyDest = p;\n  static unsigned n = 0;\n  if (n++ < 6) std::fprintf(stderr, \"[aurora] T99z22: texture copy set up by raw register writes: %dx%d at %d,%d -> %08x as %ux%u format %02x%s\\n\",\n                            w, h, left, top, addr, dw, dh, fmt, mip ? \" (half size)\" : \"\");\n  gc2pc_rawcopy_note(addr, dw, dh, fmt, mip ? 1 : 0);\n  return true;\n}\nvoid bp_efb_copy(u8, u32 value) noexcept {\n  const bool clear = reg_get(value, 1, 11) != 0;\n  if (reg_get(value, 1, 14) != 0) {\n    gc2pc_raw_copydisp(clear ? 1 : 0); /* gc2pc_rawdisp */\n  } else {\n    gc2pc_rawcopy_apply(value); /* gc2pc_rawcopytex */\n    copy_tex(g_gxState.texCopyDest, clear);\n  }\n}\n\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "  regs[0x52] = {bp_efb_copy, 0, /* alwaysHandle */ true};"
  "  regs[0x52] = {bp_efb_copy, 0, /* alwaysHandle */ true};\n  regs[0x49] = {bp_copy_reg, 0, /* alwaysHandle */ true}; /* gc2pc_rawcopytex */\n  regs[0x4A] = {bp_copy_reg, 0, true};\n  regs[0x4B] = {bp_copy_reg, 0, true};\n  regs[0x4D] = {bp_copy_reg, 0, true};")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "#include <bit>\n"
  "#include <bit>\n#include <cstdio>\n#include <cstdlib> /* gc2pc_rawcopytex */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "#include \"readback.hpp\"\n"
  "#include \"readback.hpp\"\nextern \"C\" int gc2pc_rawcopy_pending; /* gc2pc_rawcopytex (regs.cpp) */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {\n"
  "  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {\n    gc2pc_rawcopy_pending = 0; /* gc2pc_rawcopytex: the renderer's own copy set-up */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "  } else if (subCmd == GX_AURORA_LOAD_COPY_DEST) {\n    g_gxState.texCopyDest = reinterpret_cast<const void*>(reader.read<u64>());\n"
  "  } else if (subCmd == GX_AURORA_LOAD_COPY_DEST) {\n    g_gxState.texCopyDest = reinterpret_cast<const void*>(reader.read<u64>());\n    gc2pc_rawcopy_pending = 0; /* gc2pc_rawcopytex */\n")
# T99z21 gc2pc_quadtail (Test 148, Mario Golf: Toadstool Tour's main menu: big brown blocks over the screen).  A GX_QUADS draw whose vertex
# count is not a multiple of 4 (the menu signs' frames: 65 vertices) made one more quad from the last vertex and 3 indices past the
# draw: the vertices of the next draw or of nothing (giant triangles in the frame colour).  The console drops the incomplete quad.
# GX_TRIANGLES likewise keeps only whole triangles (the index list built when such a draw is merged with the next one was shifted).
# GC2PC_NO_QUADTAIL=1: as before.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "    buf.reserve_extra((vtxCount / 4) * 6 * sizeof(u16));\n\n    for (u16 v = 0; v < vtxCount; v += 4) {"
  "    buf.reserve_extra((vtxCount / 4) * 6 * sizeof(u16));\n\n    static int gc2pcQtOff = -1; if (gc2pcQtOff < 0) gc2pcQtOff = std::getenv(\"GC2PC_NO_QUADTAIL\") != nullptr ? 1 : 0; /* gc2pc_quadtail */\n    const u16 gc2pcQn = gc2pcQtOff ? vtxCount : static_cast<u16>(vtxCount & ~3u);\n    for (u16 v = 0; v < gc2pcQn; v += 4) {")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "  } else if (prim == GX_TRIANGLES) {\n    buf.reserve_extra(vtxCount * sizeof(u16));\n    for (u16 v = 0; v < vtxCount; ++v) {"
  "  } else if (prim == GX_TRIANGLES) {\n    buf.reserve_extra(vtxCount * sizeof(u16));\n    static int gc2pcTtOff = -1; if (gc2pcTtOff < 0) gc2pcTtOff = std::getenv(\"GC2PC_NO_QUADTAIL\") != nullptr ? 1 : 0; /* gc2pc_quadtail */\n    const u16 gc2pcTn = gc2pcTtOff ? vtxCount : static_cast<u16>(vtxCount - vtxCount % 3u);\n    for (u16 v = 0; v < gc2pcTn; ++v) {")
# T99z24 gc2pc_rawvpcentre (Test 151).  A game that writes its own viewports and projections at 48:9: Mario Golf's menu icons
# (a 640x448 viewport moved to -163,-102) were squeezed about that viewport's centre and spread across the wide screen; Mario
# Power Tennis' court preview (a 320x448 viewport in the left half) stayed at the far left.  xf_load_viewport asks the runtime
# (gc2pc_raw_vp, gx_wrap.cpp), which squeezes about the EFB centre and moves part-screen viewports into the 4:3 middle; the last
# projection is loaded again when the viewport changes.  GC2PC_NO_RAWVPCENTRE=1: as before.
# T99z91 gc2pc_xfpartial: viewport / projection registers written one word at a time (see the comment in the patch)
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "    if (reg >= 0x1A && reg <= 0x26) {\n      // Do not shadow unsupported partial blocks\n"
  "    if (reg >= 0x1A && reg <= 0x26) {\n      /* gc2pc_xfpartial (T99z91, Call of Duty 2: its menus drawn into a 640x480 area on a 512x448 screen, the right fifth cut\n       * off).  A game that writes the viewport (or projection) registers one word at a time, as Call of Duty 2 does, had every\n       * write dropped here: only a whole block was read, so the viewport stayed at its 640x480 start.  The words are now kept, and\n       * the last one of the block (0x1F, 0x26) loads it once all of its words have been written.  GC2PC_NO_XFPARTIAL=1: off. */\n      static int gc2pcXp = -1;\n      if (gc2pcXp < 0) gc2pcXp = std::getenv(\"GC2PC_NO_XFPARTIAL\") == nullptr ? 1 : 0;\n      if (gc2pcXp) {\n        static u8 gc2pcXpW[13 * 4];\n        static u32 gc2pcXpHave = 0;\n        __builtin_memcpy(gc2pcXpW + (reg - 0x1A) * 4, wordData, 4);\n        gc2pcXpHave |= 1u << (reg - 0x1A);\n        if (reg == 0x1F && (gc2pcXpHave & 0x3Fu) == 0x3Fu) {\n          static int said = 0;\n          if (!said) { said = 1; std::fprintf(stderr, \"[gx] T99z91 gc2pc_xfpartial: the game writes the viewport one register at a time: each viewport is used once its last register arrives\\n\"); }\n          xf_load_viewport(gc2pcXpW);\n        }\n        if (reg == 0x26 && (gc2pcXpHave & 0x1FC0u) == 0x1FC0u && !xf_block_unchanged(0x20, gc2pcXpW + 6 * 4, 7)) xf_load_projection(gc2pcXpW + 6 * 4);\n      }\n      // Do not shadow unsupported partial blocks\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "// Viewport (0x101A-0x101F)\nvoid xf_load_viewport(const u8* data) noexcept {\n"
  "// Viewport (0x101A-0x101F)\n/* gc2pc_rawvpcentre: widescreen and a game's own viewports (Mario Golf's menu icons: a 640x448 viewport moved to -163,-102;\n * Mario Power Tennis' court preview: a 320x448 viewport in the left half).  The runtime is told every viewport and may move a\n * part-screen one into the 4:3 middle; when the viewport changes after a projection was widened for the old one, that projection\n * is loaded again.  GC2PC_NO_RAWVPCENTRE=1: as before. */\nextern \"C\" int gc2pc_raw_vp(float* left, float* width, float height);\nstatic u8 gc2pcRawProjData[28];\nstatic bool gc2pcRawProjHave = false;\nvoid xf_load_projection(const u8* data) noexcept;\nvoid xf_load_viewport(const u8* data) noexcept {\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "  f32 height = -sy * 2.0f;\n  set_logical_viewport({\n      .left = ox - 340.0f - width / 2.0f,\n"
  "  f32 height = -sy * 2.0f;\n  float gc2pcL = ox - 340.0f - width / 2.0f; /* gc2pc_rawvpcentre */\n  const int gc2pcRedo = gc2pc_raw_vp(&gc2pcL, &width, height);\n  set_logical_viewport({\n      .left = gc2pcL,\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "      .zfar = oz / 1.6777215e7f,\n  });\n}\n"
  "      .zfar = oz / 1.6777215e7f,\n  });\n  if (gc2pcRedo && gc2pcRawProjHave) { /* gc2pc_rawvpcentre */\n    u8 gc2pcD[28];\n    __builtin_memcpy(gc2pcD, gc2pcRawProjData, sizeof gc2pcD);\n    xf_load_projection(gc2pcD);\n  }\n}\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "  { float pp[6] = {p0, p1, p2, p3, p4, p5}; gc2pc_raw_proj(pp, static_cast<int>(projType)); p0 = pp[0]; p1 = pp[1]; }\n"
  "  __builtin_memcpy(gc2pcRawProjData, data, sizeof gc2pcRawProjData); gc2pcRawProjHave = true; /* gc2pc_rawvpcentre */\n  { float pp[6] = {p0, p1, p2, p3, p4, p5}; gc2pc_raw_proj(pp, static_cast<int>(projType)); p0 = pp[0]; p1 = pp[1]; }\n")
# T99z24 gc2pc_pointflip (Test 151, Mario Golf: the A-button marker over the power bar was upside down).  A GX point is expanded to a
# square whose vertices 2 and 3 are its top; the point texture offset went to them, so textured points were drawn upside down.
# GC2PC_NO_POINTFLIP=1: as before.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "      vtxXfrAttrs += fmt::format(\n          \"\\n    if ((ubuf.line_texcoord_mask & (1u << {0})) != 0u) {{\"\n          \"\\n        if ((vidx & 1u) != 0u) {{ tc{0}_proj.x += ubuf.line_tex_offset; }}\"\n          \"\\n        if (vidx >= 2u) {{ tc{0}_proj.y += ubuf.line_tex_offset; }}\"\n          \"\\n    }}\",\n          i);"
  "      /* gc2pc_pointflip: vertices 2 and 3 are the TOP of the expanded square (y_sign +1 = up in NDC); GX adds the T offset to the\n       * bottom of a point, so the offset goes to vertices 0 and 1 (Mario Golf's A-button marker, a 36x36 textured point, was upside\n       * down).  GC2PC_NO_POINTFLIP=1: as before. */\n      static const char* gc2pcPtCmp = std::getenv(\"GC2PC_NO_POINTFLIP\") != nullptr ? \">=\" : \"<\";\n      vtxXfrAttrs += fmt::format(\n          \"\\n    if ((ubuf.line_texcoord_mask & (1u << {0})) != 0u) {{\"\n          \"\\n        if ((vidx & 1u) != 0u) {{ tc{0}_proj.x += ubuf.line_tex_offset; }}\"\n          \"\\n        if (vidx {1} 2u) {{ tc{0}_proj.y += ubuf.line_tex_offset; }}\"\n          \"\\n    }}\",\n          i, gc2pcPtCmp);")
# T99z19 gc2pc_rtsize (Zelda: Collector's Edition, the NES games: the game closed with no message - in the rig a crash in the renderer's
# command thread).  A viewport the game writes into the GPU's XF registers itself (raw FIFO) is processed by the renderer's command thread;
# when that happens while no frame is being recorded (between frames, right after a program switch), get_render_target_size() read the
# render passes of a frame that does not exist.  It now answers the window size then, as it does when no render pass is open.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.cpp"
  "Vec2<uint32_t> get_render_target_size() noexcept {\n  if (g_recorder.currentRenderPass < current_render_passes().size()) {"
  "Vec2<uint32_t> get_render_target_size() noexcept {\n  if (g_recorder.active() && g_recorder.currentRenderPass < current_render_passes().size()) { /* gc2pc_rtsize */")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.cpp"
  "  prevPass.resolveRect = rect;\n"
  "  prevPass.resolveRect = rect;\n  prevPass.gc2pcResolveW = gc2pcNextResolveW; /* gc2pc_copyfit */\n  prevPass.gc2pcResolveH = gc2pcNextResolveH;\n  gc2pcNextResolveW = 0;\n  gc2pcNextResolveH = 0;\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXFrameBuffer.cpp"
  "#include <algorithm>\n#include <cmath>\n"
  "#include <algorithm>\n#include <cmath>\n#include <cstdio>\n#include <cstdlib> /* gc2pc_copyfit */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXFrameBuffer.cpp"
  "namespace aurora::gx {\nvoid copy_tex(const void* dest, GXBool clear) noexcept {\n"
  "namespace aurora::gfx {\nextern uint32_t gc2pcNextResolveW, gc2pcNextResolveH; /* gc2pc_copyfit (recording.cpp) */\n}\nnamespace aurora::gx {\nvoid copy_tex(const void* dest, GXBool clear) noexcept {\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXFrameBuffer.cpp"
  "  auto& current = g_gxState.copyTextures[dest];\n  current.width = g_gxState.texCopyDstWidth;\n  current.height = g_gxState.texCopyDstHeight;\n"
  "  auto& current = g_gxState.copyTextures[dest];\n  current.width = g_gxState.texCopyDstWidth;\n  current.height = g_gxState.texCopyDstHeight;\n  current.gc2pcFracS = 1.f; /* gc2pc_copyfit */\n  current.gc2pcFracT = 1.f;\n  {\n    // T99z: the console writes a copy at its own size (half size with the box filter) into the top-left corner of the destination;\n    // GXSetTexCopyDst's size is only the texture's row length.  A copy smaller than its texture was stretched over all of it here, so\n    // a game that reads just the copied corner (Sonic Riders' speed blur: 640x480 -> 320x240 inside a 512x256 texture, read at\n    // 0..0.625 x 0..0.9375) saw a magnified picture: a ghost of everything beside it.  GC2PC_NO_COPYFIT=1: stretched as before.\n    static int gc2pcOff = -1;\n    if (gc2pcOff < 0) {\n      gc2pcOff = std::getenv(\"GC2PC_NO_COPYFIT\") != nullptr ? 1 : 0;\n    }\n    const u32 gc2pcSw = static_cast<u32>(std::max(g_gxState.texCopySrc.width, 0));\n    const u32 gc2pcSh = static_cast<u32>(std::max(g_gxState.texCopySrc.height, 0));\n    const u32 gc2pcLw = g_gxState.gc2pcCopyMip ? gc2pcSw / 2 : gc2pcSw;\n    const u32 gc2pcLh = g_gxState.gc2pcCopyMip ? gc2pcSh / 2 : gc2pcSh;\n    const u32 gc2pcDw = g_gxState.texCopyDstWidth, gc2pcDh = g_gxState.texCopyDstHeight;\n    if (gc2pcOff == 0 && gc2pcLw > 0 && gc2pcLh > 0 && gc2pcDw > 0 && gc2pcDh > 0 &&\n        (gc2pcDw >= gc2pcLw + 2 || gc2pcDh >= gc2pcLh + 2)) {\n      const float gc2pcFs = gc2pcDw > gc2pcLw ? static_cast<float>(gc2pcLw) / static_cast<float>(gc2pcDw) : 1.f;\n      const float gc2pcFt = gc2pcDh > gc2pcLh ? static_cast<float>(gc2pcLh) / static_cast<float>(gc2pcDh) : 1.f;\n      gfx::gc2pcNextResolveW = std::clamp<u32>(static_cast<u32>(std::lround(static_cast<float>(dstWidth) * gc2pcFs)), 1u, dstWidth);\n      gfx::gc2pcNextResolveH = std::clamp<u32>(static_cast<u32>(std::lround(static_cast<float>(dstHeight) * gc2pcFt)), 1u, dstHeight);\n      current.gc2pcFracS = gc2pcFs;\n      current.gc2pcFracT = gc2pcFt;\n      static const void* gc2pcSeen[16];\n      static unsigned gc2pcNs = 0;\n      bool gc2pcNew = gc2pcNs < 16;\n      for (unsigned i = 0; i < gc2pcNs; ++i) {\n        gc2pcNew = gc2pcNew && gc2pcSeen[i] != dest;\n      }\n      if (gc2pcNew) {\n        gc2pcSeen[gc2pcNs++] = dest;\n        std::fprintf(stderr, \"[aurora] T99z: EFB copy %ux%u%s into a %ux%u texture (%p): the picture fills only the top-left %ux%u, as on the console\\n\",\n                     gc2pcSw, gc2pcSh, g_gxState.gc2pcCopyMip ? \" at half size\" : \"\", gc2pcDw, gc2pcDh, dest, gc2pcLw < gc2pcDw ? gc2pcLw : gc2pcDw,\n                     gc2pcLh < gc2pcDh ? gc2pcLh : gc2pcDh);\n      }\n    } else {\n      gfx::gc2pcNextResolveW = 0;\n      gfx::gc2pcNextResolveH = 0;\n    }\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "  u8 kTex[MaxTexMtx] = {}, kPt[MaxPTTexMtx] = {};"
  "  float cTex[MaxTexMtx], cPt[MaxPTTexMtx]; /* gc2pc_copyfit: centre of the part of the texture the copy fills */\n  for (auto& x : cTex) x = 0.5f;\n  for (auto& x : cPt) x = 0.5f;\n  u8 kTex[MaxTexMtx] = {}, kPt[MaxPTTexMtx] = {};")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "      kk = (kk == 0 || kk == want) ? want : 0xff;\n"
  "      kk = (kk == 0 || kk == want) ? want : 0xff;\n      if (const auto gc2pcCi = g_gxState.copyTextures.find(data); gc2pcCi != g_gxState.copyTextures.end()) { /* gc2pc_copyfit */\n        (pt ? cPt[slot] : cTex[slot]) = 0.5f * gc2pcCi->second.gc2pcFracS;\n      }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "  const auto apply = [f, k](Mat3x4<float>& m, u8 kind) {\n"
  "  (void)k;\n  const auto apply = [f](Mat3x4<float>& m, u8 kind, float c) { /* gc2pc_copyfit */\n    const float k = (1.f - f) * c;\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "  for (u32 i = 0; i < MaxTexMtx; ++i) apply(s_gc2pcTex[i], kTex[i]);\n  for (u32 i = 0; i < MaxPTTexMtx; ++i) apply(s_gc2pcPt[i], kPt[i]);\n"
  "  for (u32 i = 0; i < MaxTexMtx; ++i) apply(s_gc2pcTex[i], kTex[i], cTex[i]); /* gc2pc_copyfit */\n  for (u32 i = 0; i < MaxPTTexMtx; ++i) apply(s_gc2pcPt[i], kPt[i], cPt[i]);\n")

# T99z2: (a) gc2pc_capsq: a small capture of the widened picture is copied from where the picture really is (runtime/gx/gx_wrap.cpp
# HLE(GXCopyTex), extension command 0x7E07; Paper Mario TTYD's squeezed X-Nauts at 48:9).  (b) gc2pc_snap2d: 2D vertices snapped to
# the console's pixel rows (The Incredibles' and SpongeBob BfBB's lines at high resolution) and depth pulled in by 1e-7 before
# clipping (Shrek 2's boot logos, exactly on the clip plane).  GC2PC_NO_CAPSQ / GC2PC_NO_SNAP2D / GC2PC_NO_DEPTHEDGE = 1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "  bool gc2pcCopyMip = false; /* gc2pc_copyfit: GXSetTexCopyDst box filter (half size) */\n"
  "  bool gc2pcCopyMip = false; /* gc2pc_copyfit: GXSetTexCopyDst box filter (half size) */\n  float gc2pcCopySrcF[4] = {}; /* gc2pc_capsq: the next copy's source in game pixels (x, y, w, h), from 0x7E07 */\n  bool gc2pcCopySrcFOn = false;\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {\n"
  "  } else if (subCmd == 0x7E07) { /* gc2pc_capsq: the next texture copy's source rectangle, 1/65536 game pixels */\n    for (int gc2pcI = 0; gc2pcI < 4; ++gc2pcI) {\n      g_gxState.gc2pcCopySrcF[gc2pcI] = static_cast<float>(static_cast<s32>(reader.read<u32>())) / 65536.f;\n    }\n    g_gxState.gc2pcCopySrcFOn = true;\n  } else if (subCmd == GX_AURORA_LOAD_COPY_SRC) {\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXFrameBuffer.cpp"
  "  const auto rect = map_logical_scissor(g_gxState.texCopySrc);\n"
  "  auto rect = map_logical_scissor(g_gxState.texCopySrc); /* gc2pc_capsq */\n  if (g_gxState.gc2pcCopySrcFOn) {\n    // T99z2: the runtime asked for a source rectangle in fractions of a game pixel (a small capture of the widened picture,\n    // copied from where the picture really is so the texture holds the console's shape).\n    g_gxState.gc2pcCopySrcFOn = false;\n    const auto [gc2pcLw, gc2pcLh] = logical_fb_size();\n    const auto [gc2pcTw, gc2pcTh] = gfx::get_render_target_size();\n    if (g_gxState.viewportPolicy != AURORA_VIEWPORT_NATIVE && gc2pcLw != 0 && gc2pcLh != 0 && gc2pcTw != 0 && gc2pcTh != 0) {\n      const float gc2pcSx = static_cast<float>(gc2pcTw) / static_cast<float>(gc2pcLw);\n      const float gc2pcSy = static_cast<float>(gc2pcTh) / static_cast<float>(gc2pcLh);\n      const float* gc2pcF = g_gxState.gc2pcCopySrcF;\n      const auto gc2pcL = std::clamp(static_cast<int32_t>(std::lround(gc2pcF[0] * gc2pcSx)), 0, static_cast<int32_t>(gc2pcTw));\n      const auto gc2pcT = std::clamp(static_cast<int32_t>(std::floor(gc2pcF[1] * gc2pcSy)), 0, static_cast<int32_t>(gc2pcTh));\n      const auto gc2pcR = std::clamp(static_cast<int32_t>(std::lround((gc2pcF[0] + gc2pcF[2]) * gc2pcSx)), gc2pcL, static_cast<int32_t>(gc2pcTw));\n      const auto gc2pcB = std::clamp(static_cast<int32_t>(std::ceil((gc2pcF[1] + gc2pcF[3]) * gc2pcSy)), gc2pcT, static_cast<int32_t>(gc2pcTh));\n      if (gc2pcR > gc2pcL && gc2pcB > gc2pcT) {\n        rect = {.x = gc2pcL, .y = gc2pcT, .width = gc2pcR - gc2pcL, .height = gc2pcB - gc2pcT};\n      }\n    }\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "#include <cstdlib> /* gc2pc_cstdlib */\n"
  "#include <cstdlib> /* gc2pc_snap2d */\n#include <string> /* gc2pc_snap2d */\n// T99z2: what every vertex shader does after its position is projected (triangles, quads, strips; not lines or points).\n// (1) The console clips a vertex exactly on the near/far plane by a fixed-point test; a float one a hair outside it (Shrek 2's\n//     boot logos and menu: z = -1.00000012 after its projection) was clipped here and nothing showed.  The depth is pulled in by\n//     one part in 10^7 before clipping, as Dolphin does.  GC2PC_NO_DEPTHEDGE=1 turns it off.\n// (2) 2D (orthographic, w = 1) vertices are snapped to the console's pixel rows: the console samples a pixel at 7/12 of it, and\n//     games shift their 2D quads by +0.5 to match, so at the console's resolution every row is covered once.  Drawn at a higher\n//     resolution, the half row between two such quads stayed uncovered (The Incredibles: a dark line through the middle of its\n//     boot movies, drawn in two halves; SpongeBob BfBB: a line along its 256x256 capture corner).  A vertex at p goes to\n//     floor(p + 5/12) game pixels (exactly the rows the console covers).  Columns are snapped too when the picture is not\n//     widened (same scale both ways); at a wide aspect only rows are, as the 2D layer is squeezed sideways.  Dolphin's \"vertex\n//     rounding\" does the same.  GC2PC_NO_SNAP2D=1 turns it off.\nstatic std::string gc2pc_vtx_post() {\n  static int gc2pcSnap = -1, gc2pcEps = -1;\n  if (gc2pcSnap < 0) gc2pcSnap = std::getenv(\"GC2PC_NO_SNAP2D\") != nullptr ? 0 : 1;\n  if (gc2pcEps < 0) gc2pcEps = std::getenv(\"GC2PC_NO_DEPTHEDGE\") != nullptr ? 0 : 1;\n  std::string s;\n  if (gc2pcEps != 0) {\n    s += \"\\n    out.pos.z = out.pos.z * 0.99999988;\";\n  }\n  if (gc2pcSnap != 0) {\n    s += \"\\n    if (out.pos.w == 1.0) {\"\n         \"\\n        let gc2pc_lv = max(ubuf.logical_viewport_size, vec2f(1.0));\"\n         \"\\n        let gc2pc_sc = ubuf.render_viewport_size / gc2pc_lv;\"\n         \"\\n        var gc2pc_p = (out.pos.xy * vec2f(0.5, -0.5) + vec2f(0.5)) * gc2pc_lv;\"\n         \"\\n        gc2pc_p.y = floor(gc2pc_p.y + 0.41666666);\"\n         \"\\n        if (abs(gc2pc_sc.x - gc2pc_sc.y) <= 0.01 * gc2pc_sc.y) {\"\n         \"\\n            gc2pc_p.x = floor(gc2pc_p.x + 0.41666666);\"\n         \"\\n        }\"\n         \"\\n        out.pos = vec4f((gc2pc_p / gc2pc_lv - vec2f(0.5)) * vec2f(2.0, -2.0), out.pos.zw);\"\n         \"\\n    }\";\n  }\n  return s;\n}\n#include <cstdlib> /* gc2pc_cstdlib */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "        vtx_attr(config, GX_VA_POS));\n  } else if (config.lineMode == 3) {"
  "        vtx_attr(config, GX_VA_POS));\n    vtxXfrAttrsPre += gc2pc_vtx_post(); /* gc2pc_snap2d */\n  } else if (config.lineMode == 3) {")

# T99z4 (Madagascar's colours).  (a) gc2pc_ztexpx: GXSetZTexture per pixel - Aurora's GXSetZTexture was empty; it now writes BP
# 0xF4/0xF5 like GDSetZTexture, the registers reach the pipeline key, and the fragment shader stores the last stage's texel as the
# pixel's depth (and fogs by it) - runtime/patches/ztexpx_*.inc.  Only where the render target has depth.  GC2PC_NO_ZTEXPX=1: off
# (the runtime's old one-value emulation comes back).  (b) gc2pc_copymem: a texture read sees every EFB copy written into its memory
# (runtime/patches/copymem_*.inc).  GC2PC_NO_COPYMEM=1: off.  Each change is guarded by its own text; the pipeline-cache version moves
# so pipelines built without the new key are rebuilt once.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "    float gc2pcFracS = 1.f, gc2pcFracT = 1.f; /* gc2pc_copyfit: part of the texture the copy fills (from the top-left) */\n"
  "    float gc2pcFracS = 1.f, gc2pcFracT = 1.f; /* gc2pc_copyfit: part of the texture the copy fills (from the top-left) */\n    u32 gc2pcSerial = 0; /* gc2pc_copymem: the order in which copies were made */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "  bool gc2pcCopySrcFOn = false;\n"
  "  bool gc2pcCopySrcFOn = false;\n  u32 gc2pcZtOp = 0, gc2pcZtFmt = 0, gc2pcZtBias = 0; /* gc2pc_ztexpx: GXSetZTexture (BP 0xF5 op / format, 0xF4 bias) */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "  u32 numIndStages = 0;\n\n  bool operator==(const ShaderConfig& rhs)"
  "  u32 numIndStages = 0;\n  u32 gc2pcZtOp = 0; /* gc2pc_ztexpx: Z texture op (1 add, 2 replace), format (0 Z8, 1 Z16, 2 Z24X8), bias */\n  u32 gc2pcZtFmt = 0;\n  u32 gc2pcZtBias = 0;\n\n  bool operator==(const ShaderConfig& rhs)")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/pipeline.hpp"
  "constexpr uint32_t GXPipelineConfigVersion = 0x67633d01; /* gc2pc_cachever (aurora 13) */"
  "constexpr uint32_t GXPipelineConfigVersion = 0x67633d02; /* gc2pc_cachever (aurora 13; T99z4 Z texture key) */")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXTev.cpp"
  "void GXSetZTexture(GXZTexOp op, GXTexFmt fmt, u32 bias) {\n  // TODO\n}"
  "void GXSetZTexture(GXZTexOp op, GXTexFmt fmt, u32 bias) {\n  /* gc2pc_ztexpx: as GDSetZTexture - BP 0xF4 = bias, 0xF5 = format (0 Z8, 1 Z16, 2 Z24X8) | op << 2 */\n  u32 zfmt = 2;\n  if (fmt == GX_TF_Z8) {\n    zfmt = 0;\n  } else if (fmt == GX_TF_Z16) {\n    zfmt = 1;\n  }\n  GX_WRITE_RAS_REG((bias & 0xFFFFFFu) | (0xF4u << 24));\n  GX_WRITE_RAS_REG(zfmt | (static_cast<u32>(op) << 2) | (0xF5u << 24));\n  __gx->bpSent = 1;\n}")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "// TEV K select (0xF6-0xFD)\n"
  "// gc2pc_ztexpx: Z texture bias (0xF4) and format / op (0xF5)\nvoid gc2pc_bp_ztex0(u8, u32 value) noexcept { g_gxState.gc2pcZtBias = value & 0xFFFFFFu; }\nvoid gc2pc_bp_ztex1(u8, u32 value) noexcept {\n  g_gxState.gc2pcZtFmt = value & 3u;\n  g_gxState.gc2pcZtOp = (value >> 2) & 3u;\n}\n\n// TEV K select (0xF6-0xFD)\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "  regs[0xF3] = {bp_alpha_compare, DirtyPipeline};\n"
  "  regs[0xF3] = {bp_alpha_compare, DirtyPipeline};\n  regs[0xF4] = {gc2pc_bp_ztex0, DirtyPipeline}; /* gc2pc_ztexpx */\n  regs[0xF5] = {gc2pc_bp_ztex1, DirtyPipeline};\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.hpp"
  "void queue_palette_conv(tex_palette_conv::ConvRequest req);\n"
  "void queue_palette_conv(tex_palette_conv::ConvRequest req);\nbool gc2pc_target_has_depth() noexcept; /* gc2pc_ztexpx: the render pass being recorded has a depth buffer */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.cpp"
  "  config.shaderConfig.fogRangeEnabled = g_gxState.fog.rangeEnabled;\n"
  "  config.shaderConfig.fogRangeEnabled = g_gxState.fog.rangeEnabled;\n  { /* gc2pc_ztexpx: GXSetZTexture per pixel (shader.cpp); GC2PC_NO_ZTEXPX=1: ignored as before */\n    static int gc2pcZtOff = -1;\n    if (gc2pcZtOff < 0) {\n      gc2pcZtOff = std::getenv(\"GC2PC_NO_ZTEXPX\") != nullptr ? 1 : 0;\n    }\n    if (gc2pcZtOff == 0 && (g_gxState.gc2pcZtOp == 1 || g_gxState.gc2pcZtOp == 2) && gfx::gc2pc_target_has_depth()) {\n      config.shaderConfig.gc2pcZtOp = g_gxState.gc2pcZtOp;\n      config.shaderConfig.gc2pcZtFmt = g_gxState.gc2pcZtFmt > 2 ? 2 : g_gxState.gc2pcZtFmt;\n      config.shaderConfig.gc2pcZtBias = g_gxState.gc2pcZtBias;\n    }\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.cpp"
  "#include \"gx.hpp\"\n"
  "#include \"gx.hpp\"\n#include <cstdlib> /* gc2pc_ztexpx */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "  info.uniformSize += sizeof(Mat3x4<float>) * 31; /* gc2pc_idmtx: + GX_IDENTITY */\n"
  "  info.uniformSize += sizeof(Mat3x4<float>) * 31; /* gc2pc_idmtx: + GX_IDENTITY */\n\n  if (config.gc2pcZtOp != 0 && config.tevStageCount > 0) { /* gc2pc_ztexpx: the last stage fetches its texture for the Z texture */\n    const auto& gc2pcZs = config.tevStages[config.tevStageCount - 1];\n    if (gc2pcZs.texMapId != GX_TEXMAP_NULL && gc2pcZs.texCoordId != GX_TEXCOORD_NULL) {\n      info.sampledTexCoords.set(gc2pcZs.texCoordId);\n      info.sampledTextures.set(gc2pcZs.texMapId);\n    }\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "    const bool needsTextureSample = uses_texture_sample(stage);\n"
  "    const bool needsTextureSample = uses_texture_sample(stage) || (config.gc2pcZtOp != 0 && i + 1 == static_cast<int>(config.tevStageCount) &&\n                                                                    stage.texMapId != GX_TEXMAP_NULL && stage.texCoordId != GX_TEXCOORD_NULL); /* gc2pc_ztexpx */\n")
# T99z16 gc2pc_ztexearly: the Z texture only reaches the depth buffer when the depth test runs after texturing
# (GXSetZCompLoc(GX_FALSE)).  With the test before texturing (the SDK default) the pixel engine tests and stores the draw's own
# depth and the Z texture is not used (Dolphin: "z-textures are not written to depth buffer if early depth test is used").
# Paper Mario TTYD resets its depth with a full-screen quad, test ALWAYS, Z texture REPLACE from a 4x4 Z8 texture of 0xFF, depth test
# BEFORE texturing: on the console the quad stores its own depth (just under the far end of its viewport) and the stage curtains
# drawn next pass the test.  Since T99z4 (gc2pc_ztexpx) the quad stored 255 / 2^24 (nearly the near plane) and every curtain pixel
# failed: no curtains on the stage, black loading / file-start screens.  Madagascar and Mario Kart: Double Dash test after texturing
# and keep the Z texture.  GC2PC_NO_ZTEXEARLY=1: the Z texture applies with either order, as in T99z4-T99z15.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.cpp"
  "    if (gc2pcZtOff == 0 && (g_gxState.gc2pcZtOp == 1 || g_gxState.gc2pcZtOp == 2) && gfx::gc2pc_target_has_depth()) {\n"
  "    static int gc2pcZtEarlyOff = -1; /* gc2pc_ztexearly */\n    if (gc2pcZtEarlyOff < 0) {\n      gc2pcZtEarlyOff = std::getenv(\"GC2PC_NO_ZTEXEARLY\") != nullptr ? 1 : 0;\n    }\n    if (gc2pcZtOff == 0 && (g_gxState.gc2pcZtOp == 1 || g_gxState.gc2pcZtOp == 2) && gfx::gc2pc_target_has_depth() &&\n        (gc2pcZtEarlyOff != 0 || !(g_gxState.zCompLocBeforeTex && g_gxState.depthCompare))) {\n")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/ztexpx_shader.inc" _gc2pcZtS)
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  if (info.usesFog) {\n    uniformPre +=\n"
  "${_gc2pcZtS}  if (info.usesFog) {\n    uniformPre +=\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "    const std::string_view fogDepth = UseReversedZ ? \"(1.0 - in.pos.z)\" : \"in.pos.z\";\n"
  "    const std::string_view fogDepth = gc2pcZt ? \"gc2pc_zt\" : (UseReversedZ ? \"(1.0 - in.pos.z)\" : \"in.pos.z\"); /* gc2pc_ztexpx */\n")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/ztexpx_out.inc" _gc2pcZtO)
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  auto shaderSource =\n      fmt::format(R\"\"\"(\n"
  "${_gc2pcZtO}  auto shaderSource =\n      fmt::format(R\"\"\"(\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXFrameBuffer.cpp"
  "  current.pixelFormat = g_gxState.pixelFmt;\n"
  "  current.pixelFormat = g_gxState.pixelFmt;\n  { /* gc2pc_copymem: the order in which copies were made */\n    static u32 gc2pcSerialNext = 0;\n    current.gc2pcSerial = ++gc2pcSerialNext;\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/tex_copy_conv.hpp"
  "bool needs_conversion(GXTexFmt fmt);\n"
  "struct Gc2pcStitchOp { /* gc2pc_copymem: draw srcRect of src into dstRect of dst (pixels: x, y, w, h); clear = clear dst first */\n  TextureHandle src;\n  TextureHandle dst;\n  float dstRect[4]{};\n  float srcRect[4]{};\n  bool clear = false;\n};\nvoid gc2pc_stitch_run(const wgpu::CommandEncoder& cmd, const std::vector<Gc2pcStitchOp>& ops);\nvoid gc2pc_queue_stitch(Gc2pcStitchOp op); /* recording.cpp: run at the start of the render pass being recorded */\n\nbool needs_conversion(GXTexFmt fmt);\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/tex_copy_conv.hpp"
  "#include <array>\n"
  "#include <array>\n#include <vector> /* gc2pc_copymem */\n")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/copymem_conv.inc" _gc2pcCmC)
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/tex_copy_conv.cpp"
  "void shutdown() {\n"
  "${_gc2pcCmC}\nvoid shutdown() {\n  g_gc2pcStitchPipelines.clear(); /* gc2pc_copymem */\n  g_gc2pcStitchLayout = {};\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/tex_copy_conv.cpp"
  "#include <absl/container/flat_hash_map.h>\n"
  "#include <absl/container/flat_hash_map.h>\n#include <algorithm>\n#include <cmath>\n#include <cstring> /* gc2pc_copymem */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/frame_packet.hpp"
  "  std::vector<tex_palette_conv::ConvRequest> paletteConvs;\n"
  "  std::vector<tex_palette_conv::ConvRequest> paletteConvs;\n  std::vector<tex_copy_conv::Gc2pcStitchOp> gc2pcStitches; /* gc2pc_copymem: run before the palette conversions */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/frame_packet.hpp"
  "#include \"tex_palette_conv.hpp\"\n"
  "#include \"tex_palette_conv.hpp\"\n#include \"tex_copy_conv.hpp\" /* gc2pc_copymem */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/recording.cpp"
  "  renderPass.paletteConvs.push_back(std::move(req));\n}\n"
  "  renderPass.paletteConvs.push_back(std::move(req));\n}\n\nvoid tex_copy_conv::gc2pc_queue_stitch(tex_copy_conv::Gc2pcStitchOp op) { /* gc2pc_copymem */\n  if (g_recorder.currentRenderPass == UINT32_MAX) {\n    return;\n  }\n  auto& renderPass = current_render_passes()[g_recorder.currentRenderPass];\n  if (renderPass.sealed) {\n    return;\n  }\n  renderPass.gc2pcStitches.push_back(std::move(op));\n}\n\nbool gc2pc_target_has_depth() noexcept { /* gc2pc_ztexpx */\n  if (g_recorder.currentRenderPass == UINT32_MAX) {\n    return true;\n  }\n  return current_render_passes()[g_recorder.currentRenderPass].target_layout().depthStencilFormat != wgpu::TextureFormat::Undefined;\n}\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/encoding.cpp"
  "  for (const auto& conv : passInfo.paletteConvs) {\n"
  "  if (!passInfo.gc2pcStitches.empty()) { /* gc2pc_copymem */\n    tex_copy_conv::gc2pc_stitch_run(cmd, passInfo.gc2pcStitches);\n  }\n  for (const auto& conv : passInfo.paletteConvs) {\n")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/copymem_tex.inc" _gc2pcCmT)
file(READ "${aurora_SOURCE_DIR}/lib/gx/texture.cpp" _gc2pcCmHave)   # T99z5 edits lines of this insertion: once it is there, never again
if (NOT _gc2pcCmHave MATCHES "gfx::TextureHandle gc2pc_copymem\\(")
  gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
    "void resolve_sampled_textures(const ShaderInfo& info) noexcept {\n"
    "${_gc2pcCmT}\nvoid resolve_sampled_textures(const ShaderInfo& info) noexcept {\n")
endif ()
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "    } else if (copyRef != nullptr) {\n      handle = copyRef->handle;\n"
  "    } else if (auto gc2pcCm = gc2pc_copymem(obj, copyRef); gc2pcCm) { /* gc2pc_copymem */\n      handle = std::move(gc2pcCm);\n    } else if (copyRef != nullptr) {\n      handle = copyRef->handle;\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "#include <cstdio>\n"
  "#include <cstdio>\n#include <algorithm>\n#include <cmath>\n#include <tuple> /* gc2pc_copymem */\n")

# T99z5 (regressions from T99z4).  (a) gc2pc_zfmt: Z texture formats read from RAM.  Since T99z4 the shader fetches the Z texture
# (the last TEV stage's texture) when GXSetZTexture is on; Mario Kart: Double Dash's depth clear (4x4 Z24X8) and Paper Mario's Z8
# texture live in plain RAM, and Aurora had no decoder for Z8/Z16/Z24X8: "convert_texture: unknown texture format 22 / 17" and
# an abort (MKDD at frame 0, TTYD at frame 661).  They are laid out like I8 / IA8 / RGBA8 and decode with those decoders, which give
# the channels the Z-texture shader reads (Z8 = alpha, Z16 = I + 256 A, Z24X8 = R G B).  (b) gc2pc_copymemfresh: old copies left
# in reused memory no longer take part in T99z4's composition (runtime/patches/copymem_fresh.inc; GC2PC_NO_COPYMEMFRESH=1: off).
# NOTE: these patches find their place by text; editing copymem_fresh.inc later would insert it a second time in an already patched
# Aurora, so change it only together with a removal step (or have the build folder's aurora-src fetched again).
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/texture_convert.cpp"
  "  case GX_TF_I8:\n    converted = DecodeTiled<TextureDecoderI8>(width, height, mips, data);\n"
  "  case GX_TF_I8:\n  case GX_TF_Z8: /* gc2pc_zfmt: Z texture in RAM, laid out as I8 */\n    converted = DecodeTiled<TextureDecoderI8>(width, height, mips, data);\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/texture_convert.cpp"
  "  case GX_TF_IA8:\n    converted = DecodeTiled<TextureDecoderIA8>(width, height, mips, data);\n"
  "  case GX_TF_IA8:\n  case GX_TF_Z16: /* gc2pc_zfmt: laid out as IA8 (high byte first = A, low byte = I) */\n    converted = DecodeTiled<TextureDecoderIA8>(width, height, mips, data);\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gfx/texture_convert.cpp"
  "  case GX_TF_RGBA8:\n    converted = BuildRGBA8FromGCN(width, height, mips, data);\n"
  "  case GX_TF_RGBA8:\n  case GX_TF_Z24X8: /* gc2pc_zfmt: laid out as RGBA8 (X in A, Z in R G B) */\n    converted = BuildRGBA8FromGCN(width, height, mips, data);\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "    case GX_TF_I8:\n    case GX_TF_IA4:\n    case GX_TF_C8:\n"
  "    case GX_TF_I8:\n    case GX_TF_Z8: /* gc2pc_zfmt */\n    case GX_TF_IA4:\n    case GX_TF_C8:\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "    case GX_TF_IA8:\n    case GX_TF_RGB565:\n    case GX_TF_RGB5A3:\n    case GX_TF_C14X2:\n"
  "    case GX_TF_IA8:\n    case GX_TF_Z16: /* gc2pc_zfmt */\n    case GX_TF_RGB565:\n    case GX_TF_RGB5A3:\n    case GX_TF_C14X2:\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "    case GX_TF_RGBA8:\n      total += div_ceil(static_cast<u32>(mipWidth), 4) * div_ceil(static_cast<u32>(mipHeight), 4) * 64;\n"
  "    case GX_TF_RGBA8:\n    case GX_TF_Z24X8: /* gc2pc_zfmt */\n      total += div_ceil(static_cast<u32>(mipWidth), 4) * div_ceil(static_cast<u32>(mipHeight), 4) * 64;\n")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/runtime/patches/copymem_fresh.inc" _gc2pcCmF)
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "gfx::TextureHandle gc2pc_copymem(const GXTexObj_& obj, const GXState::CopyTextureRef* exact) noexcept {\n"
  "${_gc2pcCmF}\ngfx::TextureHandle gc2pc_copymem(const GXTexObj_& obj, const GXState::CopyTextureRef* exact) noexcept {\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "    if (d < A || d >= A + total || !ref || ref.width == 0 || ref.height == 0 || !gc2pc_cm_compat(fmt, ref.key.format)) {\n"
  "    if (d < A || d >= A + total || !ref || ref.width == 0 || ref.height == 0 || !gc2pc_cm_compat(fmt, ref.key.format) ||\n        (&ref != exact && !gc2pc_cm_recent(ref.gc2pcSerial))) { /* T99z5: old copies elsewhere in the memory do not count */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "  std::sort(parts.begin(), parts.end(), [](const Gc2pcCmPart& a, const Gc2pcCmPart& b) { return a.ref->gc2pcSerial < b.ref->gc2pcSerial; });\n"
  "  std::sort(parts.begin(), parts.end(), [](const Gc2pcCmPart& a, const Gc2pcCmPart& b) { return a.ref->gc2pcSerial < b.ref->gc2pcSerial; });\n  if (!gc2pc_cm_fresh_off() && exact != nullptr && parts.back().ref == exact && parts.back().x == 0 && parts.back().y == 0 &&\n      parts.back().w >= W && parts.back().h >= H) {\n    return {}; /* T99z5: the newest part is the copy at the start and it covers the read: that copy is what the memory holds */\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/texture.cpp"
  "  const auto& first = *parts[0].ref;\n"
  "  const auto& first = gc2pc_cm_fresh_off() ? *parts[0].ref : *parts.back().ref; /* T99z5: the newest part sets size and scale */\n")

# T99z14 gc2pc_itw7: an indirect-texture wrap field of 7 (3-bit hardware field; the SDK names 0..6, 6 = "wrap to 0") aborted the
# renderer with "unhandled indirect wrap 7" (F-Zero GX, right after its logos).  7 now wraps to 0 like 6 (the hardware has no
# size for it) and is logged once.  GC2PC_NO_ITW7=1: off (abort as before).
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "        case GX_ITW_0:\n          return \"0.0\";\n        default:\n          FATAL(\"unhandled indirect wrap {}\", underlying(wrap));\n"
  "        case GX_ITW_0:\n          return \"0.0\";\n        default: { /* gc2pc_itw7 */\n          static int gc2pcItw7Off = -1;\n          if (gc2pcItw7Off < 0) {\n            gc2pcItw7Off = std::getenv(\"GC2PC_NO_ITW7\") != nullptr ? 1 : 0;\n          }\n          if (gc2pcItw7Off == 0 && underlying(wrap) == 7) {\n            static bool gc2pcItw7Said = false;\n            if (!gc2pcItw7Said) {\n              gc2pcItw7Said = true;\n              Log.warn(\"T99z14: indirect wrap 7 (no size on the hardware) wraps to 0 like GX_ITW_0\");\n            }\n            return \"0.0\";\n          }\n          FATAL(\"unhandled indirect wrap {}\", underlying(wrap));\n        }\n")
# T99z25 gc2pc_tileext2 (Test 152, NBA Street V3: the EA SPORTS BIG logo three times across a 48:9 screen).  gc2pc_tileext (T99z24) gave a
# clamped picture that crosses the 4:3 edge copies of itself out to the screen edge; that is right for Mario Golf's menu sky (two pictures
# twice the screen's width around a scrolling camera) but NBA Street's logo is one screen-wide picture drawn a little left of centre.  A
# clamped picture no wider than the 4:3 screen is now left alone.  The T99z24 piece below carries the new lines; a build folder that
# already holds the T99z24 piece is converted here first, so the piece is found as it is and not inserted a second time.
file(READ "${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp" _tx2)
string(FIND "${_tx2}" "      if (!whole) continue;\n      copies = static_cast<int>(std::ceil((tgt - from) / (from - other)));\n" _tx2at)
if (NOT _tx2at EQUAL -1)
  string(REPLACE "      if (!whole) continue;\n      copies = static_cast<int>(std::ceil((tgt - from) / (from - other)));\n" "      if (!whole) continue;\n      if (R - L < 1.05f * (r43 - l43)) { /* gc2pc_tileext2 (T99z25, NBA Street V3: the EA SPORTS BIG logo three times at 48:9): a clamped picture no wider than the 4:3 screen is a picture (a logo, a movie frame), not a scrolling backdrop: no copies. GC2PC_NO_TILEEXT2=1: copied as T99z24 */\n        static int gc2pcTx2 = -1; if (gc2pcTx2 < 0) gc2pcTx2 = std::getenv(\"GC2PC_NO_TILEEXT2\") == nullptr ? 1 : 0;\n        if (gc2pcTx2) { static int saidTx2 = 0; if (saidTx2 < 2) { saidTx2++; std::fprintf(stderr, \"[ws] T99z25 gc2pc_tileext2: a clamped picture no wider than the 4:3 screen (%.0f..%.0f, 4:3 area %.0f..%.0f) is left as it is: not copied to the screen edge\\n\", L, R, l43, r43); } continue; }\n      }\n      copies = static_cast<int>(std::ceil((tgt - from) / (from - other)));\n" _tx2 "${_tx2}")
  file(WRITE "${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp" "${_tx2}")
endif ()
# T99z25 gc2pc_hdrfit (Test 152, NBA Street V3 closed at the start of a match: "Reader overrun: need 2 bytes at offset 2188, have 1").
# A command whose fixed part (a draw's vertex count, a register value) runs past the end of its command list stopped the renderer.  The
# rest of that list is now skipped and logged, as for an unknown opcode (T63 did this for XF loads and display-list calls only).
# GC2PC_NO_HDRFIT=1: off (renderer stops as before).
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "    u8 opcode = cmd & CP_OPCODE_MASK;\n\n    switch (opcode) {\n    case CP_CMD_NOP:\n"
  "    u8 opcode = cmd & CP_OPCODE_MASK;\n    { /* gc2pc_hdrfit: a command whose fixed part runs past the end of its command list ends that list, not the game */\n      static int gc2pcHf = -1; if (gc2pcHf < 0) gc2pcHf = std::getenv(\"GC2PC_NO_HDRFIT\") != nullptr ? 0 : 1;\n      size_t gc2pcNeed = 0;\n      if (opcode == CP_CMD_LOAD_BP_REG || opcode == CP_CMD_LOAD_XF_REG) gc2pcNeed = 4;\n      else if (opcode == CP_CMD_LOAD_CP_REG) gc2pcNeed = 5;\n      else if (opcode == CP_CMD_LOAD_INDX_A || opcode == CP_CMD_LOAD_INDX_B || opcode == CP_CMD_LOAD_INDX_C || opcode == CP_CMD_LOAD_INDX_D) gc2pcNeed = 4;\n      else if (cmd >= 0x80 && cmd < 0xC0) gc2pcNeed = 2;\n      if (gc2pcHf && gc2pcNeed != 0 && reader.remaining() < gc2pcNeed) {\n        static unsigned nhf = 0;\n        if (nhf++ < 10) Log.error(\"command 0x{:02X} at pos {} of {} needs {} more bytes, {} left in its command list: rest of this command list skipped (gc2pc_hdrfit)\", cmd, reader.offset() - 1, size, gc2pcNeed, reader.remaining());\n        return {static_cast<u32>(size), false};\n      }\n    }\n\n    switch (opcode) {\n    case CP_CMD_NOP:\n")
# T99z91 gc2pc_blockupgrade: a build folder configured before T99z91 holds the block below in its earlier form (without gc2pc_tilepic).
# Its text no longer matches, so configuring again would insert a second copy next to it (duplicate functions, the renderer does not
# compile).  The earlier block is taken out first (from its first line to the text it was inserted in front of), then inserted anew.
file(READ "${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp" _gc2pc_cp)
string(FIND "${_gc2pc_cp}" "/* gc2pc_zfreeze: GXSetCoPlanar" _gc2pc_bs)
string(FIND "${_gc2pc_cp}" "gc2pc_tilepic" _gc2pc_np)
string(FIND "${_gc2pc_cp}" "} // namespace aurora::gx::fifo\nextern \"C\" void gc2pc_bbox_clear(void) {" _gc2pc_be)
if (NOT _gc2pc_bs EQUAL -1 AND _gc2pc_np EQUAL -1 AND _gc2pc_be GREATER _gc2pc_bs)
  string(SUBSTRING "${_gc2pc_cp}" 0 ${_gc2pc_bs} _gc2pc_h)
  string(SUBSTRING "${_gc2pc_cp}" ${_gc2pc_be} -1 _gc2pc_t)
  file(WRITE "${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp" "${_gc2pc_h}${_gc2pc_t}")
  message(STATUS "gc2pc: the earlier gc2pc_zfreeze..gc2pc_ovlext block was taken out and is inserted in its T99z91 form (gc2pc_blockupgrade)")
endif ()
# T99z24 (Test 151): the renderer functions of gc2pc_zfreeze, gc2pc_vtxskip, gc2pc_tileext and gc2pc_ovlext, inserted as one piece so
# that configuring the build folder again finds them (separate insertions at one place would each be inserted again).
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "} // namespace aurora::gx::fifo\nextern \"C\" void gc2pc_bbox_clear(void) {"
  "/* gc2pc_zfreeze: GXSetCoPlanar (genMode bit 19, \"z freeze\").  The hardware gives every triangle drawn in coplanar mode the depth\n * plane of the last triangle drawn without it, so a decal gets exactly the depth of the surface under it: Mario Power Tennis'\n * court lines (dashed and flickering when each draw interpolated its own depth), Mario Golf's menu sky band (drawn in the plane of\n * a far reference triangle so the 3D menu icons stay in front: it covered their tops).  Here the depth plane of each draw's last\n * triangle is kept in framebuffer pixels (as the depth buffer finally holds it, Dolphin's CalculateZSlope does the same), and a\n * coplanar draw's vertices take their depth from that plane (gx.cpp / shader.cpp / shader_info.cpp).  GC2PC_NO_ZFREEZE=1: off. */\nstatic bool gc2pc_zf_vtx(const uint8_t* d, u32 v, u32 vtxSize, float out[3]) noexcept {\n  const auto& vf = g_gxState.vtxFmts[g_gxState.lastVtxFmt];\n  int pnOff = -1; u32 posOff = 0, off = 0; GXAttrType posType = GX_NONE;\n  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {\n    const auto& af = vf.attrs[i];\n    const GXAttrType at = g_gxState.vtxDesc[i];\n    if (i == GX_VA_PNMTXIDX && at == GX_DIRECT) pnOff = static_cast<int>(off);\n    if (i == GX_VA_POS) { posOff = off; posType = at; }\n    switch (at) {\n    case GX_DIRECT: off += comp_type_size(static_cast<GXAttr>(i), af.type) * comp_cnt_count(static_cast<GXAttr>(i), af.cnt); break;\n    case GX_INDEX8: off += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 3 : 1; break;\n    case GX_INDEX16: off += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 6 : 2; break;\n    default: break;\n    }\n  }\n  if (posType == GX_NONE) return false;\n  const auto& pf = vf.attrs[GX_VA_POS];\n  const int ncomp = pf.cnt == GX_POS_XYZ ? 3 : 2;\n  const u32 csz = comp_type_size(GX_VA_POS, pf.type);\n  const auto& arr = g_gxState.arrays[GX_VA_POS];\n  const uint8_t* base = d + static_cast<size_t>(v) * vtxSize;\n  const uint8_t* pp; bool le = false;\n  if (posType == GX_DIRECT) {\n    pp = base + posOff;\n  } else {\n    const u32 idx = posType == GX_INDEX8 ? base[posOff] : bb_rd16(base + posOff, false);\n    if (!arr.data || (posType == GX_INDEX8 ? idx == 0xff : idx == 0xffff)) return false;\n    const u32 at = idx * arr.stride;\n    if (arr.size && at + csz * ncomp > arr.size) return false;\n    pp = static_cast<const uint8_t*>(arr.data) + at; le = arr.le;\n  }\n  const float x = bb_comp(pp, pf.type, pf.frac, le), y = bb_comp(pp + csz, pf.type, pf.frac, le);\n  const float z = ncomp == 3 ? bb_comp(pp + 2 * csz, pf.type, pf.frac, le) : 0.0f;\n  u32 mi = pnOff >= 0 ? base[pnOff] / 3 : g_gxState.currentPnMtx;\n  if (mi >= g_gxState.pnMtx.size()) mi = 0;\n  const auto& M = g_gxState.pnMtx[mi].pos;\n  const auto& P = g_gxState.proj;\n  const auto& vp = g_gxState.logicalViewport;\n  const float ex = M.m0[0] * x + M.m0[1] * y + M.m0[2] * z + M.m0[3];\n  const float ey = M.m1[0] * x + M.m1[1] * y + M.m1[2] * z + M.m1[3];\n  const float ez = M.m2[0] * x + M.m2[1] * y + M.m2[2] * z + M.m2[3];\n  const float cx = P.m0[0] * ex + P.m0[1] * ey + P.m0[2] * ez + P.m0[3];\n  const float cy = P.m1[0] * ex + P.m1[1] * ey + P.m1[2] * ez + P.m1[3];\n  const float cz = P.m2[0] * ex + P.m2[1] * ey + P.m2[2] * ez + P.m2[3];\n  const float cw = P.m3[0] * ex + P.m3[1] * ey + P.m3[2] * ez + P.m3[3];\n  if (!(cw > 1e-9f)) return false;\n  static int gc2pcEps = -1; if (gc2pcEps < 0) gc2pcEps = std::getenv(\"GC2PC_NO_DEPTHEDGE\") != nullptr ? 0 : 1;\n  const float dn = (UseReversedZ ? -cz / cw : (cz + cw) / cw) * (gc2pcEps ? 0.99999988f : 1.0f);   /* the shader's depth before the viewport */\n  const float minD = UseReversedZ ? 1.f - vp.zfar : vp.znear, maxD = UseReversedZ ? 1.f - vp.znear : vp.zfar;\n  out[0] = vp.left + (cx / cw * 0.5f + 0.5f) * vp.width;\n  out[1] = vp.top + (0.5f - cy / cw * 0.5f) * vp.height;\n  out[2] = minD + dn * (maxD - minD);\n  return true;\n}\nstatic void gc2pc_zf_ref(const uint8_t* d, u32 count, u32 vtxSize, GXPrimitive prim) noexcept {\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_ZFREEZE\") != nullptr ? 1 : 0;\n  if (off || count < 3 || vtxSize == 0) return;\n  u32 a, b, c;\n  switch (prim) {\n  case GX_QUADS: if (count < 4) return; a = (count & ~3u) - 4; b = a + 1; c = a + 2; break;\n  case GX_TRIANGLES: a = count - count % 3u - 3; b = a + 1; c = a + 2; break;\n  case GX_TRIANGLESTRIP: a = count - 3; b = count - 2; c = count - 1; break;\n  case GX_TRIANGLEFAN: a = 0; b = count - 2; c = count - 1; break;\n  default: return;\n  }\n  /* Only a draw of a single triangle or quad gives the plane (a surface, or the depth marker Mario Golf puts down right before its\n   * menu band).  The last triangle of a bigger draw is a sliver of a model: Mario Power Tennis draws its court lines straight after\n   * the players, and a player's plane put the lines behind the court.  The plane is then unknown and the coplanar draws that\n   * follow fall back to the small depth bias (gx.cpp), which keeps the lines solid. */\n  if (count > 4) { g_gxState.gc2pcZfValid = false; return; }\n  float p0[3], p1[3], p2[3];\n  if (!gc2pc_zf_vtx(d, a, vtxSize, p0) || !gc2pc_zf_vtx(d, b, vtxSize, p1) || !gc2pc_zf_vtx(d, c, vtxSize, p2)) return;\n  const double ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];\n  const double vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];\n  const double det = ux * vy - uy * vx;\n  if (std::fabs(det) < 1e-6) return;   /* a triangle with no area keeps the previous plane (as Dolphin) */\n  /* A triangle the cull mode throws away never reaches the triangle setup, so it does not set the plane either: Mario Power\n   * Tennis draws its court lines right after the players, and the last (back-facing) sliver of a player put the lines behind\n   * the court.  det > 0: clockwise on screen (y down), the front face (Aurora: FrontFace::CW); odd triangles of a strip are\n   * wound the other way. */\n  {\n    bool front = det > 0.0;\n    if (prim == GX_TRIANGLESTRIP && ((count - 3u) & 1u)) front = !front;\n    const GXCullMode cm = g_gxState.cullMode;\n    if (cm == GX_CULL_ALL || (cm == GX_CULL_BACK && !front) || (cm == GX_CULL_FRONT && front)) return;\n  }\n  const double A = (uz * vy - uy * vz) / det, B = (ux * vz - uz * vx) / det;\n  g_gxState.gc2pcZfPlane[0] = static_cast<float>(A);\n  g_gxState.gc2pcZfPlane[1] = static_cast<float>(B);\n  g_gxState.gc2pcZfPlane[2] = static_cast<float>(p0[2] - A * p0[0] - B * p0[1]);\n  g_gxState.gc2pcZfValid = true;\n}\n/* gc2pc_vtxskip: a vertex whose position index is all ones (0xFF for an 8-bit index, 0xFFFF for 16-bit) is skipped by the\n * hardware: it never reaches the triangle setup and the primitive carries on with the next vertex (Dolphin does the same).\n * Here it was drawn from past the end of the position array: Mario Power Tennis' long black diagonal line from the scoreboard\n * across the court.  Such vertices are now removed from the draw.  GC2PC_NO_VTXSKIP=1: off. */\nstatic std::vector<uint8_t> sGc2pcSkipBuf;\ntemplate <typename S>\nstatic S gc2pc_vtx_skip(S in, u16& count, u32 vtxSize) noexcept {\n  const GXAttrType pt = g_gxState.vtxDesc[GX_VA_POS];\n  if ((pt != GX_INDEX8 && pt != GX_INDEX16) || count == 0 || vtxSize == 0) return in;\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_VTXSKIP\") != nullptr ? 1 : 0;\n  if (off) return in;\n  const auto& vf = g_gxState.vtxFmts[g_gxState.lastVtxFmt];\n  u32 o = 0, posOff = 0;\n  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {\n    const auto& af = vf.attrs[i];\n    const GXAttrType at = g_gxState.vtxDesc[i];\n    if (i == GX_VA_POS) posOff = o;\n    switch (at) {\n    case GX_DIRECT: o += comp_type_size(static_cast<GXAttr>(i), af.type) * comp_cnt_count(static_cast<GXAttr>(i), af.cnt); break;\n    case GX_INDEX8: o += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 3 : 1; break;\n    case GX_INDEX16: o += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 6 : 2; break;\n    default: break;\n    }\n  }\n  if (o != vtxSize) return in;\n  const uint8_t* d = in.data();\n  auto skipped = [&](u32 v) -> bool {\n    const uint8_t* p = d + static_cast<size_t>(v) * vtxSize + posOff;\n    return pt == GX_INDEX8 ? p[0] == 0xff : (p[0] == 0xff && p[1] == 0xff);\n  };\n  u32 first = count;\n  for (u32 v = 0; v < count; ++v) if (skipped(v)) { first = v; break; }\n  if (first == count) return in;\n  sGc2pcSkipBuf.assign(d, d + static_cast<size_t>(first) * vtxSize);\n  u32 n = first;\n  for (u32 v = first + 1; v < count; ++v) {\n    if (skipped(v)) continue;\n    sGc2pcSkipBuf.insert(sGc2pcSkipBuf.end(), d + static_cast<size_t>(v) * vtxSize, d + static_cast<size_t>(v + 1) * vtxSize);\n    ++n;\n  }\n  static unsigned said = 0;\n  if (said < 3) { said++; std::fprintf(stderr, \"[gx] gc2pc_vtxskip: a draw of %u vertices has %u with the position index 0x%s (skipped, as the hardware does)\\n\", (unsigned)count, (unsigned)(count - n), pt == GX_INDEX8 ? \"ff\" : \"ffff\"); }\n  count = static_cast<u16>(n);\n  return S{sGc2pcSkipBuf.data(), sGc2pcSkipBuf.size()};\n}\n/* gc2pc_tileext (widescreen).  A 2D background built from tiles is drawn by the game only as far as a 4:3 screen needs: Mario\n * Golf's main menu sky is two 1280-wide copies of one picture placed around a scrolling camera, so at 48:9 the strip past the last\n * copy stayed black (the right eighth of the screen).  A full-height orthographic quad that already reaches past the 4:3 area on one\n * side but stops short of the screen edge is continued to the edge the way the game tiles it: a texture that repeats sideways has\n * the quad's edge (positions and texture coordinates, extrapolated along the quad) moved to the screen edge; a clamped texture shown\n * whole (s from one edge of the picture to the other) gets copies of the quad placed next to it.  GC2PC_NO_TILEEXT=1: off. */\nextern \"C\" int gc2pc_ws_area(float* l43, float* r43, float* sw, float* sh);\nstatic std::vector<uint8_t> sGc2pcTileBuf;\nstatic inline void gc2pc_wr_be32(uint8_t* p, float f) noexcept { u32 u; std::memcpy(&u, &f, 4); p[0] = u >> 24; p[1] = u >> 16; p[2] = u >> 8; p[3] = u; }\ntemplate <typename S>\nstatic S gc2pc_tile_ext(S in, GXPrimitive prim, u16& count, u32 vtxSize) noexcept {\n  if (prim != GX_QUADS || count < 4 || (count & 3u) || count > 4096 || vtxSize == 0 || g_gxState.projType != GX_ORTHOGRAPHIC || g_gxState.numTevStages == 0) return in;\n  float l43, r43, sw, sh;\n  if (!gc2pc_ws_area(&l43, &r43, &sw, &sh)) return in;\n  u32 texMask = 0; int nRep = 0, nClamp = 0;\n  const Mat3x4<float>* TM[8] = {};\n  for (u32 s = 0; s < g_gxState.numTevStages && s < g_gxState.tevStages.size(); ++s) {\n    const auto& ts = g_gxState.tevStages[s];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    if (ts.texCoordId >= GX_MAX_TEXCOORD) return in;\n    const auto& tcg = g_gxState.tcgs[ts.texCoordId];\n    if (tcg.type != GX_TG_MTX2x4 || tcg.src < GX_TG_TEX0 || tcg.src > GX_TG_TEX7) return in;\n    const GXTexWrapMode ws = g_gxState.loadedTextures[ts.texMapId].wrap_s();\n    if (ws == GX_REPEAT || ws == GX_MIRROR) nRep++; else nClamp++;\n    const int n = tcg.src - GX_TG_TEX0;\n    const Mat3x4<float>* m = nullptr;\n    if (tcg.mtx != GX_IDENTITY) {\n      const u32 ti = (static_cast<u32>(tcg.mtx) - GX_TEXMTX0) / 3;\n      if (ti >= g_gxState.texMtxs.size()) return in;\n      m = &g_gxState.texMtxs[ti];\n    }\n    if ((texMask >> n & 1u) && TM[n] != m) return in;   /* one coordinate through two matrices: leave it */\n    texMask |= 1u << n; TM[n] = m;\n  }\n  if (texMask == 0 || (nRep && nClamp)) return in;\n  const bool rep = nRep > 0;\n  const auto& vf = g_gxState.vtxFmts[g_gxState.lastVtxFmt];\n  int pnOff = -1; u32 off = 0, posOff = 0; u32 tOff[8] = {}; GXAttrType posType = GX_NONE;\n  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {\n    const auto& af = vf.attrs[i];\n    const GXAttrType at = g_gxState.vtxDesc[i];\n    if (i == GX_VA_PNMTXIDX && at == GX_DIRECT) pnOff = static_cast<int>(off);\n    if (i == GX_VA_POS) { posOff = off; posType = at; }\n    if (i >= GX_VA_TEX0 && (texMask >> (i - GX_VA_TEX0) & 1u)) {\n      if (at != GX_DIRECT || (rep && af.type != GX_F32)) return in;\n      tOff[i - GX_VA_TEX0] = off;\n    }\n    switch (at) {\n    case GX_DIRECT: off += comp_type_size(static_cast<GXAttr>(i), af.type) * comp_cnt_count(static_cast<GXAttr>(i), af.cnt); break;\n    case GX_INDEX8: off += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 3 : 1; break;\n    case GX_INDEX16: off += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 6 : 2; break;\n    default: break;\n    }\n  }\n  const auto& pf = vf.attrs[GX_VA_POS];\n  if (posType != GX_DIRECT || pf.type != GX_F32 || off != vtxSize) return in;\n  const int ncomp = pf.cnt == GX_POS_XYZ ? 3 : 2;\n  const auto& P = g_gxState.proj;\n  const auto& vp = g_gxState.logicalViewport;\n  const uint8_t* d = in.data();\n  const u32 n0 = count;\n  bool copied = false;\n  auto tex_s = [&](const uint8_t* base, int n) -> float {\n    const auto& tf = vf.attrs[GX_VA_TEX0 + n];\n    const u32 tsz = comp_type_size(static_cast<GXAttr>(GX_VA_TEX0 + n), tf.type);\n    const float s = bb_comp(base + tOff[n], tf.type, tf.frac, false);\n    const float t = tf.cnt == GX_TEX_ST ? bb_comp(base + tOff[n] + tsz, tf.type, tf.frac, false) : 0.0f;\n    return TM[n] ? TM[n]->m0[0] * s + TM[n]->m0[1] * t + TM[n]->m0[3] : s;\n  };\n  for (u32 q = 0; q + 4 <= n0; q += 4) {\n    float sx[4], sy[4];\n    for (u32 k = 0; k < 4; ++k) {\n      const uint8_t* base = d + static_cast<size_t>(q + k) * vtxSize;\n      const float x = bb_comp(base + posOff, GX_F32, 0, false), y = bb_comp(base + posOff + 4, GX_F32, 0, false);\n      const float z = ncomp == 3 ? bb_comp(base + posOff + 8, GX_F32, 0, false) : 0.0f;\n      u32 mi = pnOff >= 0 ? base[pnOff] / 3 : g_gxState.currentPnMtx;\n      if (mi >= g_gxState.pnMtx.size()) mi = 0;\n      const auto& M = g_gxState.pnMtx[mi].pos;\n      const float ex = M.m0[0] * x + M.m0[1] * y + M.m0[2] * z + M.m0[3];\n      const float ey = M.m1[0] * x + M.m1[1] * y + M.m1[2] * z + M.m1[3];\n      const float ez = M.m2[0] * x + M.m2[1] * y + M.m2[2] * z + M.m2[3];\n      const float cx = P.m0[0] * ex + P.m0[1] * ey + P.m0[2] * ez + P.m0[3];\n      const float cy = P.m1[0] * ex + P.m1[1] * ey + P.m1[2] * ez + P.m1[3];\n      sx[k] = vp.left + (cx * 0.5f + 0.5f) * vp.width;\n      sy[k] = vp.top + (0.5f - cy * 0.5f) * vp.height;\n    }\n    int ord[4] = {0, 1, 2, 3};\n    std::sort(ord, ord + 4, [&](int a, int b) { return sx[a] < sx[b]; });\n    const float L = 0.5f * (sx[ord[0]] + sx[ord[1]]), R = 0.5f * (sx[ord[2]] + sx[ord[3]]);\n    if (std::fabs(sx[ord[0]] - sx[ord[1]]) > 0.5f || std::fabs(sx[ord[2]] - sx[ord[3]]) > 0.5f || R - L < 8.0f) continue;   /* not an upright rectangle */\n    const float y0 = std::min(std::min(sy[0], sy[1]), std::min(sy[2], sy[3])), y1 = std::max(std::max(sy[0], sy[1]), std::max(sy[2], sy[3]));\n    if (y0 > 0.05f * sh || y1 < 0.95f * sh) continue;   /* not as tall as the screen */\n    int mv[2], fx[2]; float tgt, from;\n    if (R > r43 + 1.0f && R < sw - 1.0f && L <= r43 - 1.0f) { mv[0] = ord[2]; mv[1] = ord[3]; fx[0] = ord[0]; fx[1] = ord[1]; tgt = sw + 2.0f; from = R; }\n    else if (L < l43 - 1.0f && L > 1.0f && R >= l43 + 1.0f) { mv[0] = ord[0]; mv[1] = ord[1]; fx[0] = ord[2]; fx[1] = ord[3]; tgt = -2.0f; from = L; }\n    else continue;\n    if (std::fabs(sy[mv[0]] - sy[fx[0]]) > std::fabs(sy[mv[0]] - sy[fx[1]])) std::swap(fx[0], fx[1]);   /* pair each moved corner with the corner on its row */\n    const float other = 0.5f * (sx[fx[0]] + sx[fx[1]]);\n    { /* gc2pc_tilepic (T99z91, Call of Duty 2: its intro movies two or three times side by side at 48:9).  A quad that shows its picture\n       * at most once sideways and is less than 1.5 times as wide as the 4:3 screen is one picture (a movie frame), not a tiled backdrop:\n       * it keeps its place, whether its texture repeats or is clamped (gc2pc_tileext2 allowed only 1.05 times; Call of Duty 2 draws its\n       * movies 1.25 times as wide, a 640-wide viewport on a 512-wide screen).  Mario Golf's sky quads are twice the 4:3 width.\n       * GC2PC_NO_TILEPIC=1: off. */\n      static int gc2pcTp = -1; if (gc2pcTp < 0) gc2pcTp = std::getenv(\"GC2PC_NO_TILEPIC\") == nullptr ? 1 : 0;\n      if (gc2pcTp && R - L < 1.5f * (r43 - l43)) {\n        float mx = 0.0f;\n        for (int n = 0; n < 8; ++n) {\n          if (!(texMask >> n & 1u)) continue;\n          for (int j = 0; j < 2; ++j) { const float span = std::fabs(tex_s(d + static_cast<size_t>(q + mv[j]) * vtxSize, n) - tex_s(d + static_cast<size_t>(q + fx[j]) * vtxSize, n)); if (span > mx) mx = span; }\n        }\n        if (mx <= 1.01f) { static int saidTp = 0; if (saidTp < 2) { saidTp++; std::fprintf(stderr, \"[ws] T99z91 gc2pc_tilepic: a picture shown once (%.0f..%.0f, 4:3 area %.0f..%.0f, %.2f of its width) keeps its place: not repeated to the screen edge\\n\", L, R, l43, r43, mx); } continue; }\n      }\n    }\n    int copies = 0;\n    if (!rep) {   /* clamped: only a quad that shows its whole picture sideways (s spans a whole number of widths) is a tile */\n      bool whole = true;\n      for (int n = 0; n < 8 && whole; ++n) {\n        if (!(texMask >> n & 1u)) continue;\n        for (int j = 0; j < 2 && whole; ++j) {\n          const float a = tex_s(d + static_cast<size_t>(q + fx[j]) * vtxSize, n), b = tex_s(d + static_cast<size_t>(q + mv[j]) * vtxSize, n);\n          const float span = std::fabs(b - a);\n          if (span < 0.99f || std::fabs(span - std::round(span)) > 0.01f) whole = false;\n        }\n      }\n      if (!whole) continue;\n      if (R - L < 1.05f * (r43 - l43)) { /* gc2pc_tileext2 (T99z25, NBA Street V3: the EA SPORTS BIG logo three times at 48:9): a clamped picture no wider than the 4:3 screen is a picture (a logo, a movie frame), not a scrolling backdrop: no copies. GC2PC_NO_TILEEXT2=1: copied as T99z24 */\n        static int gc2pcTx2 = -1; if (gc2pcTx2 < 0) gc2pcTx2 = std::getenv(\"GC2PC_NO_TILEEXT2\") == nullptr ? 1 : 0;\n        if (gc2pcTx2) { static int saidTx2 = 0; if (saidTx2 < 2) { saidTx2++; std::fprintf(stderr, \"[ws] T99z25 gc2pc_tileext2: a clamped picture no wider than the 4:3 screen (%.0f..%.0f, 4:3 area %.0f..%.0f) is left as it is: not copied to the screen edge\\n\", L, R, l43, r43); } continue; }\n      }\n      copies = static_cast<int>(std::ceil((tgt - from) / (from - other)));\n      if (copies < 1 || copies > 4 || count + 4u * copies > 65535u) continue;\n    }\n    if (!copied) { sGc2pcTileBuf.assign(in.data(), in.data() + in.size()); copied = true; }\n    if (rep) {\n      const float t = (tgt - other) / (from - other);\n      uint8_t* w = sGc2pcTileBuf.data();\n      for (int j = 0; j < 2; ++j) {\n        uint8_t* mb = w + static_cast<size_t>(q + mv[j]) * vtxSize;\n        const uint8_t* fb = d + static_cast<size_t>(q + fx[j]) * vtxSize;\n        const uint8_t* ob = d + static_cast<size_t>(q + mv[j]) * vtxSize;\n        for (int c = 0; c < ncomp; ++c) {\n          const float a = bb_comp(fb + posOff + 4 * c, GX_F32, 0, false), b = bb_comp(ob + posOff + 4 * c, GX_F32, 0, false);\n          gc2pc_wr_be32(mb + posOff + 4 * c, a + t * (b - a));\n        }\n        for (int n = 0; n < 8; ++n) {\n          if (!(texMask >> n & 1u)) continue;\n          const int tc = vf.attrs[GX_VA_TEX0 + n].cnt == GX_TEX_ST ? 2 : 1;\n          for (int c = 0; c < tc; ++c) {\n            const float a = bb_comp(fb + tOff[n] + 4 * c, GX_F32, 0, false), b = bb_comp(ob + tOff[n] + 4 * c, GX_F32, 0, false);\n            gc2pc_wr_be32(mb + tOff[n] + 4 * c, a + t * (b - a));\n          }\n        }\n      }\n    } else {\n      float D[2][3] = {};   /* per row: the quad's width in vertex space */\n      for (int j = 0; j < 2; ++j) {\n        const uint8_t* fb = d + static_cast<size_t>(q + fx[j]) * vtxSize;\n        const uint8_t* ob = d + static_cast<size_t>(q + mv[j]) * vtxSize;\n        for (int c = 0; c < ncomp; ++c) D[j][c] = bb_comp(ob + posOff + 4 * c, GX_F32, 0, false) - bb_comp(fb + posOff + 4 * c, GX_F32, 0, false);\n      }\n      for (int k = 1; k <= copies; ++k) {\n        const size_t at = sGc2pcTileBuf.size();\n        sGc2pcTileBuf.insert(sGc2pcTileBuf.end(), d + static_cast<size_t>(q) * vtxSize, d + static_cast<size_t>(q + 4) * vtxSize);\n        for (int v = 0; v < 4; ++v) {\n          const int row = (v == mv[0] || v == fx[0]) ? 0 : 1;\n          uint8_t* nb = sGc2pcTileBuf.data() + at + static_cast<size_t>(v) * vtxSize;\n          for (int c = 0; c < ncomp; ++c) gc2pc_wr_be32(nb + posOff + 4 * c, bb_comp(nb + posOff + 4 * c, GX_F32, 0, false) + static_cast<float>(k) * D[row][c]);\n        }\n        count = static_cast<u16>(count + 4);\n      }\n    }\n    static int said = 0;\n    if (said < 2) { said++; std::fprintf(stderr, \"[ws] T99z24 gc2pc_tileext: a full-height background tile (%.0f..%.0f of a %.0f-wide screen, 4:3 area %.0f..%.0f, %s texture) is continued to the screen edge%s\\n\", L, R, sw, l43, r43, rep ? \"repeating\" : \"clamped\", rep ? \"\" : \" with copies of it\"); }\n  }\n  if (!copied) return in;\n  return S{sGc2pcTileBuf.data(), sGc2pcTileBuf.size()};\n}\n/* gc2pc_ovlext (widescreen).  A flat textured quad that a game puts right in front of its camera to cover the whole screen (a dark\n * tint, a vignette, the black around a wipe) is widened with the 3D scene, so at 48:9 it covered only the 4:3 middle and the live\n * scene showed beside it (Mario Power Tennis' \"Versus\" screen: a darkened 4:3 box in the middle of the stadium).  A quad drawn with\n * a perspective camera, all four corners at one distance, as tall as the screen and at least as wide as the 4:3 area, is extended\n * to the screen edges; its texture coordinates are extrapolated along it (a clamped texture repeats its edge, so a wipe's shape is\n * kept and its black reaches the edges).  A full-height quad that shows a capture of the screen (an EFB copy of the widened frame:\n * the halves of the \"Versus\" picture that tear apart) and was drawn inside the 4:3 area is stretched back to the place the capture\n * came from (extending it would smear its edge across the sides).  A still picture of the screen's shape (a menu background)\n * keeps its shape.  GC2PC_NO_OVLEXT=1: off. */\nstatic bool gc2pc_rd_comp(const uint8_t* p, GXCompType t, u8 frac, float* out) noexcept { *out = bb_comp(p, t, frac, false); return true; }\nstatic bool gc2pc_wr_comp(uint8_t* p, GXCompType t, u8 frac, float v) noexcept {\n  const float sc = static_cast<float>(1u << (frac & 31));\n  switch (t) {\n  case GX_F32: gc2pc_wr_be32(p, v); return true;\n  case GX_S16: { const float r = std::round(v * sc); if (r < -32768.f || r > 32767.f) return false; const s16 q = static_cast<s16>(r); p[0] = static_cast<u16>(q) >> 8; p[1] = static_cast<u16>(q) & 0xff; return true; }\n  case GX_U16: { const float r = std::round(v * sc); if (r < 0.f || r > 65535.f) return false; const u16 q = static_cast<u16>(r); p[0] = q >> 8; p[1] = q & 0xff; return true; }\n  case GX_S8: { const float r = std::round(v * sc); if (r < -128.f || r > 127.f) return false; p[0] = static_cast<u8>(static_cast<s8>(r)); return true; }\n  case GX_U8: { const float r = std::round(v * sc); if (r < 0.f || r > 255.f) return false; p[0] = static_cast<u8>(r); return true; }\n  default: return false;\n  }\n}\nstatic std::vector<uint8_t> sGc2pcOvlBuf;\ntemplate <typename S>\nstatic S gc2pc_ovl_ext(S in, GXPrimitive prim, u32 count, u32 vtxSize) noexcept {\n  if (prim != GX_QUADS || count < 4 || (count & 3u) || count > 64 || vtxSize == 0 || g_gxState.numTevStages == 0) return in;\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_OVLEXT\") != nullptr ? 1 : 0;\n  if (off) return in;\n  float l43, r43, sw, sh;\n  if (!gc2pc_ws_area(&l43, &r43, &sw, &sh)) return in;\n  /* copy mode: the draw samples a picture of the whole screen (a capture of the widened frame) */\n  int nTex = 0, nCopy = 0;\n  for (u32 st = 0; st < g_gxState.numTevStages && st < g_gxState.tevStages.size(); ++st) {\n    const auto& ts = g_gxState.tevStages[st];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    nTex++;\n    /* a picture of the whole screen: an EFB copy is a capture of the widened frame; any other texture of the screen's shape at\n     * least half its size is a still picture made for 4:3 (a menu background), left alone */\n    const auto& tobj = g_gxState.loadedTextures[ts.texMapId];\n    const auto ci = g_gxState.copyTextures.find(tobj.data);\n    const u32 tw = ci != g_gxState.copyTextures.end() ? ci->second.width : tobj.width(), th = ci != g_gxState.copyTextures.end() ? ci->second.height : tobj.height();\n    if (tw * 2 >= static_cast<u32>(0.9f * sw) && th * 2 >= static_cast<u32>(0.9f * sh) &&\n        std::fabs(static_cast<float>(tw) / static_cast<float>(std::max(1u, th)) - sw / sh) < 0.1f * (sw / sh)) {\n      if (ci == g_gxState.copyTextures.end()) return in;   /* a still picture of the screen's shape (a menu background): keeps its shape */\n      nCopy++;\n    }\n    /* gc2pc_ovlpic (T99z91, Resident Evil 4's title at 48:9: its picture was smeared sideways across both sides).  A large picture in a\n     * colour format (CMPR, RGB565, RGB5A3, RGBA8, C8; at least 256x128) is a picture, not a tint or a wipe mask: extending its quad only\n     * repeats its edge column across the sides, so it keeps its 4:3 place.  GC2PC_NO_OVLPIC=1: extended as before. */\n    else if (ci == g_gxState.copyTextures.end() && tw >= 256u && th >= 128u) {\n      static int gc2pcOp = -1; if (gc2pcOp < 0) gc2pcOp = std::getenv(\"GC2PC_NO_OVLPIC\") == nullptr ? 1 : 0;\n      const u32 gc2pcF = tobj.format();\n      if (gc2pcOp && (gc2pcF == GX_TF_CMPR || gc2pcF == GX_TF_RGB565 || gc2pcF == GX_TF_RGB5A3 || gc2pcF == GX_TF_RGBA8 || gc2pcF == GX_TF_C8)) {\n        static int saidP = 0; if (saidP < 2) { saidP++; std::fprintf(stderr, \"[ws] T99z91 gc2pc_ovlpic: a %ux%u picture (format %u) in front of the camera keeps its 4:3 place: not extended with its edge\\n\", tw, th, gc2pcF); }\n        return in;\n      }\n    }\n  }\n  const bool copyMode = nCopy > 0;   /* a capture (with or without a mask over it): stretched back, never extended with its edge */\n  if (!copyMode && g_gxState.projType != GX_PERSPECTIVE) return in;\n  const float xs = (r43 - l43) / sw, cx0 = 0.5f * (l43 + r43);\n  const auto& vf = g_gxState.vtxFmts[g_gxState.lastVtxFmt];\n  int pnOff = -1; u32 o = 0, posOff = 0; u32 tOff[8] = {}; GXAttrType tType[8] = {}; GXAttrType posType = GX_NONE;\n  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {\n    const auto& af = vf.attrs[i];\n    const GXAttrType at = g_gxState.vtxDesc[i];\n    if (i == GX_VA_PNMTXIDX && at == GX_DIRECT) pnOff = static_cast<int>(o);\n    if (i == GX_VA_POS) { posOff = o; posType = at; }\n    if (i >= GX_VA_TEX0) { tOff[i - GX_VA_TEX0] = o; tType[i - GX_VA_TEX0] = at; }\n    switch (at) {\n    case GX_DIRECT: o += comp_type_size(static_cast<GXAttr>(i), af.type) * comp_cnt_count(static_cast<GXAttr>(i), af.cnt); break;\n    case GX_INDEX8: o += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 3 : 1; break;\n    case GX_INDEX16: o += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 6 : 2; break;\n    default: break;\n    }\n  }\n  const auto& pf = vf.attrs[GX_VA_POS];\n  if (posType != GX_DIRECT || o != vtxSize) return in;\n  for (int n = 0; n < 8; ++n) if (tType[n] != GX_NONE && tType[n] != GX_DIRECT) return in;   /* indexed texture coordinates cannot be moved */\n  const int ncomp = pf.cnt == GX_POS_XYZ ? 3 : 2;\n  const u32 psz = comp_type_size(GX_VA_POS, pf.type);\n  const auto& P = g_gxState.proj;\n  const auto& vp = g_gxState.logicalViewport;\n  const uint8_t* d = in.data();\n  bool copied = false;\n  for (u32 q = 0; q + 4 <= count; q += 4) {\n    float sx[4], sy[4], w4[4];\n    bool ok = true;\n    for (u32 k = 0; k < 4 && ok; ++k) {\n      const uint8_t* base = d + static_cast<size_t>(q + k) * vtxSize;\n      const float x = bb_comp(base + posOff, pf.type, pf.frac, false), y = bb_comp(base + posOff + psz, pf.type, pf.frac, false);\n      const float z = ncomp == 3 ? bb_comp(base + posOff + 2 * psz, pf.type, pf.frac, false) : 0.0f;\n      u32 mi = pnOff >= 0 ? base[pnOff] / 3 : g_gxState.currentPnMtx;\n      if (mi >= g_gxState.pnMtx.size()) mi = 0;\n      const auto& M = g_gxState.pnMtx[mi].pos;\n      const float ex = M.m0[0] * x + M.m0[1] * y + M.m0[2] * z + M.m0[3];\n      const float ey = M.m1[0] * x + M.m1[1] * y + M.m1[2] * z + M.m1[3];\n      const float ez = M.m2[0] * x + M.m2[1] * y + M.m2[2] * z + M.m2[3];\n      const float cx = P.m0[0] * ex + P.m0[1] * ey + P.m0[2] * ez + P.m0[3];\n      const float cy = P.m1[0] * ex + P.m1[1] * ey + P.m1[2] * ez + P.m1[3];\n      const float cw = P.m3[0] * ex + P.m3[1] * ey + P.m3[2] * ez + P.m3[3];\n      if (!(cw > 1e-6f)) { ok = false; break; }\n      w4[k] = cw;\n      sx[k] = vp.left + (cx / cw * 0.5f + 0.5f) * vp.width;\n      sy[k] = vp.top + (0.5f - cy / cw * 0.5f) * vp.height;\n    }\n    if (!ok) continue;\n    const float wmin = std::min(std::min(w4[0], w4[1]), std::min(w4[2], w4[3])), wmax = std::max(std::max(w4[0], w4[1]), std::max(w4[2], w4[3]));\n    if (wmax - wmin > 1e-4f * wmax) continue;   /* not flat in front of the camera */\n    int ord[4] = {0, 1, 2, 3};\n    std::sort(ord, ord + 4, [&](int a, int b) { return sx[a] < sx[b]; });\n    const float L = 0.5f * (sx[ord[0]] + sx[ord[1]]), R = 0.5f * (sx[ord[2]] + sx[ord[3]]);\n    if (std::fabs(sx[ord[0]] - sx[ord[1]]) > 0.5f || std::fabs(sx[ord[2]] - sx[ord[3]]) > 0.5f || R - L < 8.0f) continue;\n    const float y0 = std::min(std::min(sy[0], sy[1]), std::min(sy[2], sy[3])), y1 = std::max(std::max(sy[0], sy[1]), std::max(sy[2], sy[3]));\n    float s0, s1;   /* new edges along the quad, 0 = left, 1 = right */\n    const float slack = 0.1f * (r43 - l43);\n    if (copyMode) {   /* a capture of the widened frame put back over the screen: drawn at the console's place, i.e. stretched back out */\n      if (y1 - y0 < 0.9f * sh || L < l43 - slack || R > r43 + slack) continue;   /* not a full-height piece inside the 4:3 area */\n      s0 = (cx0 + (L - cx0) / xs - L) / (R - L); s1 = (cx0 + (R - cx0) / xs - L) / (R - L);\n    } else {\n      if (y1 - y0 < 0.1f * sh) continue;                /* a thin strip: not a cover */\n      if (L > l43 + 1.0f || R < r43 - 1.0f) continue;   /* not as wide as the 4:3 picture */\n      if (L <= -1.0f && R >= sw + 1.0f) continue;       /* already covers the screen */\n      s0 = (std::min(L, -2.0f) - L) / (R - L); s1 = (std::max(R, sw + 2.0f) - L) / (R - L);\n    }\n    int lf[2] = {ord[0], ord[1]}, rt[2] = {ord[2], ord[3]};\n    if (std::fabs(sy[lf[0]] - sy[rt[0]]) > std::fabs(sy[lf[0]] - sy[rt[1]])) std::swap(rt[0], rt[1]);   /* rows */\n    if (!copied) { sGc2pcOvlBuf.assign(in.data(), in.data() + in.size()); copied = true; }\n    std::vector<uint8_t> save(sGc2pcOvlBuf.begin() + static_cast<size_t>(q) * vtxSize, sGc2pcOvlBuf.begin() + static_cast<size_t>(q + 4) * vtxSize);\n    bool wrote = true;\n    for (int j = 0; j < 2 && wrote; ++j) {\n      const uint8_t* lb = d + static_cast<size_t>(q + lf[j]) * vtxSize;\n      const uint8_t* rb = d + static_cast<size_t>(q + rt[j]) * vtxSize;\n      uint8_t* nl = sGc2pcOvlBuf.data() + static_cast<size_t>(q + lf[j]) * vtxSize;\n      uint8_t* nr = sGc2pcOvlBuf.data() + static_cast<size_t>(q + rt[j]) * vtxSize;\n      auto lerp_attr = [&](u32 aoff, GXCompType t, u8 frac, u32 csz, int nc) {\n        for (int c = 0; c < nc && wrote; ++c) {\n          float a, b; gc2pc_rd_comp(lb + aoff + csz * c, t, frac, &a); gc2pc_rd_comp(rb + aoff + csz * c, t, frac, &b);\n          wrote = gc2pc_wr_comp(nl + aoff + csz * c, t, frac, a + s0 * (b - a)) && gc2pc_wr_comp(nr + aoff + csz * c, t, frac, a + s1 * (b - a));\n        }\n      };\n      lerp_attr(posOff, pf.type, pf.frac, psz, ncomp);\n      for (int n = 0; n < 8 && wrote && !copyMode; ++n) {   /* copy mode keeps the texture coordinates: the capture is stretched back */\n        if (tType[n] != GX_DIRECT) continue;\n        const auto& tf = vf.attrs[GX_VA_TEX0 + n];\n        lerp_attr(tOff[n], tf.type, tf.frac, comp_type_size(static_cast<GXAttr>(GX_VA_TEX0 + n), tf.type), tf.cnt == GX_TEX_ST ? 2 : 1);\n      }\n    }\n    if (!wrote) { std::copy(save.begin(), save.end(), sGc2pcOvlBuf.begin() + static_cast<size_t>(q) * vtxSize); continue; }   /* a value out of its format's range: leave the quad */\n    static int saidC = 0, saidO = 0; int& said = copyMode ? saidC : saidO;\n    if (said < 3) { said++; std::fprintf(stderr, copyMode ? \"[ws] T99z24 gc2pc_ovlext: a screen capture drawn back at %.0f..%.0f (of %.0f) is stretched to where it came from\\n\" : \"[ws] T99z24 gc2pc_ovlext: a flat quad in front of the camera covering the 4:3 picture (%.0f..%.0f of %.0f) is extended to the screen edges\\n\", L, R, sw); }\n  }\n  if (!copied) return in;\n  return S{sGc2pcOvlBuf.data(), sGc2pcOvlBuf.size()};\n}\n} // namespace aurora::gx::fifo\nextern \"C\" void gc2pc_bbox_clear(void) {")
# T99z24 gc2pc_zfreeze (Test 151).  GXSetCoPlanar ("z freeze", genMode bit 19) gives a triangle the depth plane of the last
# triangle drawn without it; the renderer ignored it.  Mario Power Tennis: court lines dashed and flickering in matches; Mario
# Golf: the main menu sky band covered the tops of the 3D icons (it is drawn in the plane of a far triangle).  The last
# triangle's depth plane is kept per draw (command_processor.cpp) and coplanar draws take their depth from it.
# GC2PC_NO_ZFREEZE=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "  GXTexOffset pointTexOffset = GX_TO_ZERO;\n"
  "  GXTexOffset pointTexOffset = GX_TO_ZERO;\n  bool gc2pcCoplanar = false; /* gc2pc_zfreeze: genMode bit 19 (GXSetCoPlanar) */\n  float gc2pcZfPlane[3] = {0.0f, 0.0f, 0.0f}; /* depth = [0] * x + [1] * y + [2], framebuffer pixels (logical) */\n  bool gc2pcZfValid = false;\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "  u8 fogRangeEnabled : 1 = false;\n  u8 pad1 : 5 = 0;\n"
  "  u8 fogRangeEnabled : 1 = false;\n  u8 gc2pcZf : 1 = 0; /* gc2pc_zfreeze */\n  u8 pad1 : 4 = 0;\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.hpp"
  "  bool lightingEnabled : 1 = false;\n  u8 lineMode : 2 = 0;\n};"
  "  bool lightingEnabled : 1 = false;\n  u8 lineMode : 2 = 0;\n  bool gc2pcZf : 1 = false; /* gc2pc_zfreeze */\n};")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "  g_gxState.numIndStages = reg_get(value, 3, 16);\n"
  "  g_gxState.numIndStages = reg_get(value, 3, 16);\n  g_gxState.gc2pcCoplanar = reg_get(value, 1, 19) != 0; /* gc2pc_zfreeze */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.cpp"
  "    config.shaderConfig.lineMode = 0;\n  }\n"
  "    config.shaderConfig.lineMode = 0;\n  }\n  { /* gc2pc_zfreeze: only coplanar draws that test <= or == (decals on a surface: court lines, Golf's menu band).  Mario Power Tennis\n     * also leaves coplanar on while it draws its players with <: given the plane of the last surface they vanished behind the court. */\n    static int gc2pcZfOff = -1;\n    if (gc2pcZfOff < 0) gc2pcZfOff = std::getenv(\"GC2PC_NO_ZFREEZE\") != nullptr ? 1 : 0;\n    config.shaderConfig.gc2pcZf = (!gc2pcZfOff && g_gxState.gc2pcCoplanar && g_gxState.gc2pcZfValid && config.shaderConfig.lineMode == 0 && (g_gxState.depthFunc == GX_LEQUAL || g_gxState.depthFunc == GX_EQUAL)) ? 1 : 0;\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.cpp"
  "  const auto [polygonOffset, polygonOffsetScale] = polygon_offset_for_cull_mode(cullMode);\n"
  "  auto [polygonOffset, polygonOffsetScale] = polygon_offset_for_cull_mode(cullMode);\n  { /* gc2pc_zfreeze fallback: a coplanar draw that wins depth ties (LEQUAL) with no usable plane is pulled a hair towards the\n     * camera, so a decal does not lose half its ties to the surface under it (dashed, flickering court lines). */\n    static int gc2pcCopOff = -1;\n    if (gc2pcCopOff < 0) gc2pcCopOff = std::getenv(\"GC2PC_NO_ZFREEZE\") != nullptr ? 1 : 0;\n    if (!gc2pcCopOff && !config.shaderConfig.gc2pcZf && g_gxState.gc2pcCoplanar && g_gxState.depthCompare && g_gxState.depthFunc == GX_LEQUAL) {\n      polygonOffset -= 8.0f;\n      polygonOffsetScale -= 2.0f;\n    }\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "      .uniformSize = 8 + 8 + 64,\n  };\n"
  "      .uniformSize = 8 + 8 + 64,\n  };\n  if (config.gc2pcZf) { /* gc2pc_zfreeze */\n    info.uniformSize += 16;\n    info.gc2pcZf = true;\n  }\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "    buf.append(texture_size_bias(get_texture(static_cast<GXTexMapID>(i))));\n  }\n}\n"
  "    buf.append(texture_size_bias(get_texture(static_cast<GXTexMapID>(i))));\n  }\n  if (info.gc2pcZf) { /* gc2pc_zfreeze: the coplanar plane in this draw's clip space (z = x * clip.x + y * clip.y + z * clip.w) */\n    const auto& vp = g_gxState.logicalViewport;\n    const float A = g_gxState.gc2pcZfPlane[0], B = g_gxState.gc2pcZfPlane[1], C = g_gxState.gc2pcZfPlane[2];\n    const float minD = UseReversedZ ? 1.f - vp.zfar : vp.znear, maxD = UseReversedZ ? 1.f - vp.znear : vp.zfar;\n    const float R = (maxD - minD) != 0.0f ? (maxD - minD) : 1.0f;\n    const float fin0 = A * (vp.left + 0.5f * vp.width) + B * (vp.top + 0.5f * vp.height) + C;\n    buf.append(Vec4<float>{A * 0.5f * vp.width / R, -B * 0.5f * vp.height / R, (fin0 - minD) / R, 0.0f});\n  }\n}\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  if (!prevColorNormalized && !prevAlphaNormalized) {\n"
  "  if (config.gc2pcZf) {\n    uniBufAttrs += \"\\n    gc2pc_zf: vec4f,\"; /* gc2pc_zfreeze */\n  }\n  if (!prevColorNormalized && !prevAlphaNormalized) {\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader.cpp"
  "  vtxXfrAttrsPre += fmt::format(\n      \"\\n    let nrm_tmp = vec4f({}, 0.0) * ubuf.nrm_mtx[in_pnmtxidx];\""
  "  if (config.gc2pcZf && config.lineMode == 0) { /* gc2pc_zfreeze: depth from the coplanar plane */\n    vtxXfrAttrsPre += \"\\n    out.pos.z = ubuf.gc2pc_zf.x * out.pos.x + ubuf.gc2pc_zf.y * out.pos.y + ubuf.gc2pc_zf.z * out.pos.w;\";\n  }\n  vtxXfrAttrsPre += fmt::format(\n      \"\\n    let nrm_tmp = vec4f({}, 0.0) * ubuf.nrm_mtx[in_pnmtxidx];\"")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "  if (!gc2pc_bbox_alpha(vertexData.data(), vtxCount, vtxSize, prim)) ttyd_bbox_draw(vertexData.data(), vtxCount, vtxSize);\n  const bool cleanState"
  "  if (!gc2pc_bbox_alpha(vertexData.data(), vtxCount, vtxSize, prim)) ttyd_bbox_draw(vertexData.data(), vtxCount, vtxSize);\n  if (!g_gxState.gc2pcCoplanar) gc2pc_zf_ref(vertexData.data(), vtxCount, vtxSize, prim); /* gc2pc_zfreeze */\n  const bool cleanState")
# T99z24 gc2pc_vtxskip (Test 151).  A vertex whose position index is all ones (0xFF / 0xFFFF) is skipped by the hardware;
# it was drawn from past the end of the array (Mario Power Tennis: a long black diagonal line across the court).  Such
# vertices are removed from the draw.  Comes before the gc2pc_tileext block, whose draw line calls it.  GC2PC_NO_VTXSKIP=1: off.
#   (its function is in the T99z24 piece above)
# T99z24 gc2pc_tileext (Test 151).  Widescreen: a full-height 2D background tile whose texture repeats sideways and that already
# reaches past the 4:3 area but stops short of the screen edge is stretched to the edge with its texture coordinates (the
# repeat draws the next copy).  Mario Golf main menu at 48:9: the right eighth of the sky was black.  GC2PC_NO_TILEEXT=1: off.
# Same block, gc2pc_ovlext: a flat quad a game puts in front of its camera to cover the whole screen (a tint, a wipe) is extended to
# the screen edges, and a full-height piece of an EFB copy of the screen drawn inside the 4:3 area is stretched back to where it was
# captured (Mario Power Tennis' "Versus" screen showed a 4:3 box in the middle of the live stadium).  GC2PC_NO_OVLEXT=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "  const auto vertexData = reader.take(totalVtxBytes);\n  if (g_gxState.cullMode == GX_CULL_ALL"
  "  const auto vertexData = gc2pc_ovl_ext(gc2pc_tile_ext(gc2pc_vtx_skip(reader.take(totalVtxBytes), vtxCount, vtxSize), prim, vtxCount, vtxSize), prim, vtxCount, vtxSize); /* gc2pc_tileext, gc2pc_ovlext, gc2pc_vtxskip */\n  if (vtxCount == 0) return; /* gc2pc_vtxskip: every vertex skipped */\n  if (g_gxState.cullMode == GX_CULL_ALL")
# T99z24 gc2pc_ztexearly2 (Test 151, Paper Mario: the curtain played behind the scene again).  gc2pc_ztexearly (T99z16) changed
# text that gc2pc_ztexpx checks for, so configuring an already patched build folder again inserted a second ztexpx block
# that applies the Z texture even when the depth test runs before texturing.  A final check after every such block clears
# it in that case.  GC2PC_NO_ZTEXEARLY=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.cpp"
  "  u8 vtxOffset = 0;\n  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {\n"
  "  { /* gc2pc_ztexearly2: the Z texture never reaches the depth buffer when the depth test runs before texturing (T99z16).  The\n     * gc2pc_ztexpx block above was inserted a second time when the build folder was configured again (its text had been changed\n     * by gc2pc_ztexearly), and that copy applied the Z texture regardless: Paper Mario's curtains drawn behind the scene again.\n     * This runs after every copy.  GC2PC_NO_ZTEXEARLY=1: off. */\n    static int gc2pcZe2Off = -1;\n    if (gc2pcZe2Off < 0) gc2pcZe2Off = std::getenv(\"GC2PC_NO_ZTEXEARLY\") != nullptr ? 1 : 0;\n    if (!gc2pcZe2Off && g_gxState.zCompLocBeforeTex && g_gxState.depthCompare) {\n      config.shaderConfig.gc2pcZtOp = 0;\n      config.shaderConfig.gc2pcZtFmt = 0;\n      config.shaderConfig.gc2pcZtBias = 0;\n    }\n  }\n  u8 vtxOffset = 0;\n  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {\n")
# T99z25 gc2pc_rawvpcopy (Test 152, Mario Power Tennis' "Versus" screen at 48:9: the two characters squeezed thin in the middle).  A
# texture copy taken from a part-screen viewport that gc2pc_rawvpcentre moved into the 4:3 middle asks the runtime where that picture
# really is (gc2pc_raw_copy_src, gx_wrap.cpp) and reads it from there, through T99z2's source rectangle.  GC2PC_NO_RAWVPCOPY=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXFrameBuffer.cpp"
  "#include <cstdlib> /* gc2pc_copyfit */\n"
  "#include <cstdlib> /* gc2pc_copyfit */\nextern \"C\" int gc2pc_raw_copy_src(int left, int top, int width, int height, float* out); /* gc2pc_rawvpcopy (gx_wrap.cpp) */\n")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/dolphin/gx/GXFrameBuffer.cpp"
  "void copy_tex(const void* dest, GXBool clear) noexcept {\n  auto rect = map_logical_scissor(g_gxState.texCopySrc); /* gc2pc_capsq */\n"
  "void copy_tex(const void* dest, GXBool clear) noexcept {\n  if (!g_gxState.gc2pcCopySrcFOn) { /* gc2pc_rawvpcopy: a copy of a moved part-screen viewport reads where its picture was drawn */\n    float gc2pcRv[4];\n    if (gc2pc_raw_copy_src(g_gxState.texCopySrc.x, g_gxState.texCopySrc.y, g_gxState.texCopySrc.width, g_gxState.texCopySrc.height, gc2pcRv) != 0) {\n      for (int gc2pcI = 0; gc2pcI < 4; ++gc2pcI) {\n        g_gxState.gc2pcCopySrcF[gc2pcI] = gc2pcRv[gc2pcI];\n      }\n      g_gxState.gc2pcCopySrcFOn = true;\n    }\n  }\n  auto rect = map_logical_scissor(g_gxState.texCopySrc); /* gc2pc_capsq */\n")
# T99z25 gc2pc_zfproj (Test 152, TRIAL: Mario Power Tennis' object shadows flashing in matches).  gc2pc_zfreeze gives a coplanar
# decal the depth plane of the last single triangle or quad drawn without coplanar mode.  A plane that came from a 2D draw (a HUD
# quad) is meaningless for a 3D decal and the other way round: when the projection type changes outside coplanar mode, the kept
# plane is dropped (the decal falls back to the small pull towards the camera).  GC2PC_NO_ZFPROJ=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "  g_gxState.projType = static_cast<GXProjectionType>(projType);\n  auto& proj = g_gxState.proj;\n"
  "  { /* gc2pc_zfproj */\n    static int gc2pcZpOff = -1;\n    if (gc2pcZpOff < 0) gc2pcZpOff = std::getenv(\"GC2PC_NO_ZFPROJ\") != nullptr ? 1 : 0;\n    if (!gc2pcZpOff && !g_gxState.gc2pcCoplanar && g_gxState.projType != static_cast<GXProjectionType>(projType)) g_gxState.gc2pcZfValid = false;\n  }\n  g_gxState.projType = static_cast<GXProjectionType>(projType);\n  auto& proj = g_gxState.proj;\n")
# T99z25 gc2pc_zfline (Test 152, TRIAL: Mario Golf's putting-green grid lines broken and not meeting).  GX lines get no coplanar
# plane (the renderer draws them as thin quads in the shader) and the zfreeze fallback's pull towards the camera is sized for
# surfaces; a thin line quad has almost no slope to scale it with, so a coplanar line on a hilly green still lost its depth ties in
# places.  Coplanar lines that win ties (LEQUAL) are pulled further.  GC2PC_NO_ZFLINE=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/gx.cpp"
  "  }\n  const bool hasAlpha = efb_has_alpha(g_gxState.pixelFmt);\n"
  "  }\n  { /* gc2pc_zfline */\n    static int gc2pcZlOff = -1;\n    if (gc2pcZlOff < 0) gc2pcZlOff = std::getenv(\"GC2PC_NO_ZFLINE\") != nullptr || std::getenv(\"GC2PC_NO_ZFREEZE\") != nullptr ? 1 : 0;\n    if (!gc2pcZlOff && config.shaderConfig.lineMode != 0 && g_gxState.gc2pcCoplanar && g_gxState.depthCompare && g_gxState.depthFunc == GX_LEQUAL) {\n      polygonOffset -= 56.0f;\n      polygonOffsetScale -= 2.0f;\n    }\n  }\n  const bool hasAlpha = efb_has_alpha(g_gxState.pixelFmt);\n")
# T99z25 gc2pc_auroraguard (Test 152, Resident Evil 4 and F-Zero GX: the renderer crashed reading a vertex or matrix array through a
# pointer like a6fbdffba700e20c; RE4's crash dump shows the indexed matrix load reading it).  The runtime hands GXSetArray to the
# renderer as a special command (0x50) carrying a 64-bit host pointer.  When a game's own command list is out of step (RE4 already
# leaves badlist_N.bin files), game bytes can be read as that command and garbage becomes an array's address.  An array-base command
# whose pointer is not a user-space host address now ends that command list (logged), as an unknown opcode does.
# GC2PC_NO_AURORAGUARD=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "    case GX_AURORA: {\n      handle_aurora(reader);\n      break;\n    }\n"
  "    case GX_AURORA: {\n      { /* gc2pc_auroraguard: an array-base command whose pointer is not a host address means the list is out of step */\n        static int gc2pcAgOff = -1;\n        if (gc2pcAgOff < 0) gc2pcAgOff = std::getenv(\"GC2PC_NO_AURORAGUARD\") != nullptr ? 1 : 0;\n        ByteReader gc2pcR = reader;\n        u16 gc2pcSub = 0;\n        u64 gc2pcPtr = 0;\n        if (!gc2pcAgOff && gc2pcR.try_read(gc2pcSub) && gc2pcSub >= GX_AURORA_LOAD_ARRAYBASE && gc2pcSub <= (GX_AURORA_LOAD_ARRAYBASE | 0x0f) &&\n            (!gc2pcR.try_read(gc2pcPtr) || (gc2pcPtr >> 47) != 0 || (gc2pcPtr != 0 && gc2pcPtr < 0x10000))) {\n          static unsigned nag = 0;\n          if (nag++ < 10) Log.error(\"array-base command at pos {} of {} carries {:016X}, not a host address: this command list is out of step, rest skipped (gc2pc_auroraguard)\", reader.offset() - 1, size, gc2pcPtr);\n          return {static_cast<u32>(size), false};\n        }\n      }\n      handle_aurora(reader);\n      break;\n    }\n")
# T99z91 gc2pc_rbguard: see the comment in the patch
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "      handle_aurora(reader);\n      break;\n    }\n"
  "      { /* gc2pc_rbguard (T99z91, Fight Night Round 2: the renderer stopped with \"Reader overrun\" in handle_capture_peeks after Play\n         * Now).  A readback capture is written by the runtime in one piece: when its entries run past the end of the command list, the\n         * list is out of step (a game's bytes read as a command), so the rest of the list is skipped instead of stopping the renderer. */\n        static int gc2pcRgOff = -1;\n        if (gc2pcRgOff < 0) gc2pcRgOff = std::getenv(\"GC2PC_NO_RBGUARD\") != nullptr ? 1 : 0;\n        ByteReader gc2pcR = reader;\n        u16 gc2pcSub = 0;\n        u64 gc2pcS = 0, gc2pcQ = 0;\n        u32 gc2pcN = 0;\n        if (!gc2pcRgOff && gc2pcR.try_read(gc2pcSub) && (gc2pcSub == GX_AURORA_READBACK_CAPTURE_PEEKS || gc2pcSub == GX_AURORA_READBACK_CAPTURE_COPIES)) {\n          const bool full = gc2pcR.try_read(gc2pcS) && gc2pcR.try_read(gc2pcQ) && gc2pcR.try_read(gc2pcN);\n          const u64 need = gc2pcSub == GX_AURORA_READBACK_CAPTURE_PEEKS ? 1ull + 13ull * gc2pcN : 16ull * gc2pcN;\n          if (!full || need > gc2pcR.remaining()) {\n            static unsigned nrg = 0;\n            if (nrg++ < 10) Log.error(\"readback command at pos {} of {} needs {} more bytes than its command list holds: this command list is out of step, rest skipped (gc2pc_rbguard)\", reader.offset() - 1, size, need);\n            return {static_cast<u32>(size), false};\n          }\n        }\n      }\n      handle_aurora(reader);\n      break;\n    }\n")
# T99z26 gc2pc_indtc (Test 153, F-Zero GX closed in its attract demo: "WebGPU error: unresolved value 'tex0_uv'" in
# "var ind0_texel = tex0_uv * ...").  The shader generator writes the indirect texture coordinate code for every TEV stage that has
# an indirect wrap, matrix or add-previous set, but the pass that decides which texture coordinates the shader declares skipped
# stages whose indirect stage number is past the enabled count.  Such a stage read a coordinate that was never declared and the
# shader did not compile.  The same stages now mark their coordinate (and texture) as used.  GC2PC_NO_INDTC=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/shader_info.cpp"
  "    // Skip if not enabled\n    if (stage.indTexStage >= config.numIndStages) {\n      continue;\n    }\n"
  "    { /* gc2pc_indtc: the fragment shader builds the indirect texture coordinate of every stage with indirect wrap, matrix or add-prev, enabled indirect stage or not; mark its coordinate as used here too */\n      static int gc2pcItcOff = -1;\n      if (gc2pcItcOff < 0) gc2pcItcOff = std::getenv(\"GC2PC_NO_INDTC\") != nullptr ? 1 : 0;\n      const bool gc2pcUtc = stage.indTexMtxId != GX_ITM_OFF || stage.indTexWrapS != GX_ITW_OFF || stage.indTexWrapT != GX_ITW_OFF || stage.indTexAddPrev;\n      if (!gc2pcItcOff && gc2pcUtc && stage.indTexStage >= config.numIndStages) {\n        if (stage.texCoordId != GX_TEXCOORD_NULL) info.sampledTexCoords.set(stage.texCoordId);\n        if (stage.texMapId != GX_TEXMAP_NULL && (stage.indTexMtxId != GX_ITM_OFF || stage.indTexAddPrev)) info.sampledTextures.set(stage.texMapId);\n      }\n    }\n    // Skip if not enabled\n    if (stage.indTexStage >= config.numIndStages) {\n      continue;\n    }\n")
# T99z26 gc2pc_xfbounds (Test 153, F-Zero GX stopped at random in its attract demo: "Invalid vertex type", with the whole vertex
# descriptor holding PowerPC code).  A command list the game was still building was read as GPU commands; one of its words was
# an XF load running past the end of the post-transform matrices, and Aurora's bounds checks (CHECK) are compiled out in release
# builds, so the write ran on through tcgs and texCoordScales into vtxDesc.  On the console XF memory has fixed areas and a write
# cannot reach anything else.  Now a load that runs past the end of its area is split there: the part inside goes where it did,
# the rest goes on to the next area (or is dropped where the console has no memory).  GC2PC_NO_XFBOUNDS=1: as before.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/regs.cpp"
  "bool copy_xf_data(u32 addr, const u8* data, u32 len, std::endian e) noexcept {\n  if (addr < 0x78) {\n"
  "bool copy_xf_data(u32 addr, const u8* data, u32 len, std::endian e) noexcept {\n  { /* gc2pc_xfbounds */\n    static int gc2pcXbOff = -1;\n    if (gc2pcXbOff < 0) gc2pcXbOff = std::getenv(\"GC2PC_NO_XFBOUNDS\") != nullptr ? 1 : 0;\n    if (!gc2pcXbOff && len != 0) {\n      const u32 gc2pcEnd = addr < 0x78 ? 0x78u : addr < 0xF0 ? 0xF0u : (addr >= 0x400 && addr < 0x45A) ? 0x45Au : (addr >= 0x500 && addr < 0x5F0) ? 0x5F0u : (addr >= 0x600 && addr < 0x680) ? 0x680u : 0u;\n      if (gc2pcEnd != 0 && addr + len > gc2pcEnd) {\n        static unsigned gc2pcXbN = 0;\n        if (gc2pcXbN++ < 8) Log.warn(\"gc2pc_xfbounds: XF load of {} words at 0x{:03X} runs past its area (ends 0x{:03X}); split there\", len, addr, gc2pcEnd);\n        const u32 gc2pcIn = gc2pcEnd - addr;\n        const bool gc2pcOk = copy_xf_data(addr, data, gc2pcIn, e);\n        if (gc2pcEnd < 0x1000) (void)copy_xf_data(gc2pcEnd, data + gc2pcIn * 4, len - gc2pcIn, e);\n        return gc2pcOk;\n      }\n    }\n  }\n  if (addr < 0x78) {\n")

# T99z32 gc2pc_ovlrepair: T99z31 changed a line inside gc2pc_ovlidx's inserted text (T99z30), so the next configure no longer found
# that text and inserted gc2pc_ovlidx a second time (build error).  Before T99z30's patch runs: the T99z31 line is put back as T99z30
# wrote it, and a second copy of gc2pc_ovlidx (from such a configure) is removed.  T99z31's fix comes back below as gc2pc_ovlbar,
# a separate function that leaves T99z30's text alone.
set(gc2pcRepF "${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp")
if (EXISTS "${gc2pcRepF}")
  file(READ "${gc2pcRepF}" gc2pcRepT)
  set(gc2pcRepOld "const bool bar = (T < -0.5f && B < 0.5f * sh) || (B > sh + 0.5f && T > 0.5f * sh);   /* from past an edge into the screen */")
  set(gc2pcRepNew "static int ovlbar = -1; if (ovlbar < 0) ovlbar = std::getenv(\"GC2PC_NO_OVLBAR\") == nullptr ? 1 : 0;   /* gc2pc_ovlbar (T99z31) */\n  const float edge = ovlbar ? 0.5f : -0.5f;   /* gc2pc_ovlbar: a letterbox bar may start at the edge itself */\n  const bool bar = (T < edge && B < 0.5f * sh) || (B > sh - edge && T > 0.5f * sh);   /* from an edge into the screen */")
  set(gc2pcRepMark "/* gc2pc_ovlidx (T99z30, widescreen).")
  set(gc2pcRepCh 0)
  string(FIND "${gc2pcRepT}" "${gc2pcRepNew}" gc2pcRepAt)
  if (NOT gc2pcRepAt EQUAL -1)
    string(REPLACE "${gc2pcRepNew}" "${gc2pcRepOld}" gc2pcRepT "${gc2pcRepT}")
    set(gc2pcRepCh 1)
  endif ()
  string(FIND "${gc2pcRepT}" "${gc2pcRepMark}" gc2pcRepI1)
  string(FIND "${gc2pcRepT}" "${gc2pcRepMark}" gc2pcRepI2 REVERSE)
  if (NOT gc2pcRepI1 EQUAL -1 AND gc2pcRepI2 GREATER gc2pcRepI1)
    string(SUBSTRING "${gc2pcRepT}" 0 ${gc2pcRepI1} gc2pcRepHead)
    string(SUBSTRING "${gc2pcRepT}" ${gc2pcRepI2} -1 gc2pcRepTail)
    set(gc2pcRepT "${gc2pcRepHead}${gc2pcRepTail}")
    set(gc2pcRepCh 1)
  endif ()
  if (gc2pcRepCh)
    file(WRITE "${gc2pcRepF}" "${gc2pcRepT}")
    message(STATUS "gc2pc: T99z32 repaired command_processor.cpp (T99z31's edit undone, gc2pc_ovlidx once)")
  endif ()
endif ()

# T99z30 gc2pc_ovlidx (Test 156, Super Mario Strikers at 48:9: the white flash after the stadium fly-by, the menus' backdrops and
# bars covered only the 4:3 middle).  These are orthographic quads whose positions come from an array, which gc2pc_ovlext (it moves
# vertices in the draw) could not widen.  A screen capture, a cover or an edge bar whose sides are the 4:3 edges gets its projection
# widened for that draw.  GC2PC_NO_OVLIDX=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "static void draw_prim(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, ByteReader& reader) noexcept {"
  "/* gc2pc_ovlidx (T99z30, widescreen).  A 2D quad the game draws over the whole console screen with an orthographic camera is kept\n * in the 4:3 middle like the rest of the 2D picture.  Some of them belong to the whole screen, not to the 4:3 picture:\n *  - a capture of the screen put back over it (an EFB copy, often tinted);\n *  - a cover or a letterbox bar filled from a small texture (a fade or flash, a menu's backdrop, the bars of a cut-scene).\n * Super Mario Strikers at 48:9: the white flash when the fly-by ends, its menus' backdrops and bars covered only the 4:3 middle.\n * gc2pc_ovlext stretches such quads by moving their vertices, which it can only do when the positions are in the draw; here the\n * positions come from an array (Strikers), so the draw's projection is widened instead, for this draw only.  Only a quad whose\n * sides are the 4:3 edges is spread to the screen edges: the whole height, or a bar from the top or bottom edge that reaches past\n * it.  A picture (a menu background, a banner: a texture larger than 64x64 that is not a copy) stays.  GC2PC_NO_OVLIDX=1: off. */\nstruct Gc2pcOvlIdx {\n  bool on = false;\n  Mat4x4<float> saved;\n  ~Gc2pcOvlIdx() { if (on) { g_gxState.proj = saved; g_gxState.dirty |= DirtyUniform; } }\n};\nstatic void gc2pc_ovl_idx(Gc2pcOvlIdx& g, const uint8_t* d, GXPrimitive prim, u32 count, u32 vtxSize) noexcept {\n  if (prim != GX_QUADS || count != 4 || vtxSize == 0 || g_gxState.projType != GX_ORTHOGRAPHIC) return;\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_OVLIDX\") != nullptr ? 1 : 0;\n  float l43, r43, sw, sh;\n  if (!gc2pc_ws_area(&l43, &r43, &sw, &sh)) return;\n  float sx[4], sy[4];\n  for (u32 k = 0; k < 4; ++k) {\n    float p[3];\n    if (!gc2pc_zf_vtx(d, k, vtxSize, p)) return;\n    sx[k] = p[0]; sy[k] = p[1];\n  }\n  const float L = std::min(std::min(sx[0], sx[1]), std::min(sx[2], sx[3])), R = std::max(std::max(sx[0], sx[1]), std::max(sx[2], sx[3]));\n  const float T = std::min(std::min(sy[0], sy[1]), std::min(sy[2], sy[3])), B = std::max(std::max(sy[0], sy[1]), std::max(sy[2], sy[3]));\n  const float tol = 0.02f * (r43 - l43);\n  if (std::fabs(L - l43) > tol || std::fabs(R - r43) > tol) return;   /* not exactly the width of the 4:3 picture */\n  const bool full = T <= 0.02f * sh && B >= 0.98f * sh;\n  if (off) return;\n  { const GXAttrType pt = g_gxState.vtxDesc[GX_VA_POS]; if (pt != GX_INDEX8 && pt != GX_INDEX16) return; }   /* positions in the draw: gc2pc_ovlext's case */\n  const bool bar = (T < -0.5f && B < 0.5f * sh) || (B > sh + 0.5f && T > 0.5f * sh);   /* from past an edge into the screen */\n  if (!full && !bar) return;\n  int nCopy = 0;\n  for (u32 st = 0; st < g_gxState.numTevStages && st < g_gxState.tevStages.size(); ++st) {\n    const auto& ts = g_gxState.tevStages[st];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    const auto& to = g_gxState.loadedTextures[ts.texMapId];\n    if (g_gxState.copyTextures.find(to.data) != g_gxState.copyTextures.end()) { nCopy++; continue; }\n    if (to.width() > 64 || to.height() > 64) return;   /* a picture: stays in the 4:3 picture */\n  }\n  if (nCopy && !full) return;\n  const auto& vp = g_gxState.logicalViewport;\n  if (!(vp.width > 1.0f)) return;\n  const float k = sw / (r43 - l43), c = (0.5f * (l43 + r43) - vp.left) * 2.0f / vp.width - 1.0f;\n  g.saved = g_gxState.proj; g.on = true;\n  auto& P = g_gxState.proj;\n  P.m0[0] = k * P.m0[0] + c * (1.0f - k) * P.m3[0];\n  P.m0[1] = k * P.m0[1] + c * (1.0f - k) * P.m3[1];\n  P.m0[2] = k * P.m0[2] + c * (1.0f - k) * P.m3[2];\n  P.m0[3] = k * P.m0[3] + c * (1.0f - k) * P.m3[3];\n  g_gxState.dirty |= DirtyUniform;\n  static int said = 0;\n  if (said < 4) { said++; std::fprintf(stderr, \"[ws] T99z30 gc2pc_ovlidx: a %s over the 4:3 picture (%.0f..%.0f x %.0f..%.0f, screen %.0fx%.0f) is spread to the screen edges\\n\", nCopy ? \"screen capture\" : full ? \"cover\" : \"bar\", L, R, T, B, sw, sh); }\n}\nstatic void draw_prim(GXPrimitive prim, GXVtxFmt fmt, u16 vtxCount, ByteReader& reader) noexcept {")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "return; /* gc2pc_cullall */\n"
  "return; /* gc2pc_cullall */\n  Gc2pcOvlIdx gc2pcOvlIdx; gc2pc_ovl_idx(gc2pcOvlIdx, vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_ovlidx: restored when the draw is sent */\n")

# T99z32 gc2pc_ovlbar + gc2pc_postshift (Test 158).  gc2pc_ovlbar: Strikers' cut-scene letterbox bars (they start AT the screen edge)
# spread to the screen edges, as T99z31 did, now in its own function.  gc2pc_postshift: a capture drawn back a few pixels beside its
# first draw (a glow or blur made of shifted copies) gets that sideways offset divided by the wide factor (LEGO Star Wars II's glow:
# a ghost of the characters at 48:9).  Both change the draw's projection for that draw only.  Inserted in front of T99z30's text and
# after its call, so no earlier patch's text is touched.  GC2PC_NO_OVLBAR=1 / GC2PC_NO_POSTSHIFT=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_ovlidx (T99z30, widescreen)."
  "/* gc2pc_postshift (T99z32, widescreen).  A post-processing pass that draws a capture of the screen (an EFB copy) back with a small\n * sideways offset (a glow or blur built from shifted copies) offsets it in game pixels.  At a wide shape one game pixel across is\n * wider on screen than on the console (48:9: three times), so the shifted copies land three times as far apart and show as a ghost\n * beside everything bright (LEGO Star Wars II: the glow pass adds the scene shifted by one pixel at 1/2 and 1/4 size; at 48:9 a\n * double image around the characters).  An orthographic quad that samples only copies and shows its copy a few pixels to the side of\n * where the first quad drawing that same copy showed it gets that sideways offset divided by the wide factor (the draw's projection moved\n * sideways for that draw).  GC2PC_NO_POSTSHIFT=1: off. */\nstruct Gc2pcProjKeep {\n  bool on = false;\n  Mat4x4<float> saved;\n  ~Gc2pcProjKeep() { if (on) { g_gxState.proj = saved; g_gxState.dirty |= DirtyUniform; } }\n};\nstatic void gc2pc_post_shift(Gc2pcProjKeep& g, const uint8_t* d, GXPrimitive prim, u32 count, u32 vtxSize) noexcept {\n  if (prim != GX_QUADS || count != 4 || vtxSize == 0 || g_gxState.projType != GX_ORTHOGRAPHIC || g_gxState.numTevStages == 0) return;\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_POSTSHIFT\") != nullptr ? 1 : 0;\n  if (off) return;\n  float l43, r43, sw, sh;\n  if (!gc2pc_ws_area(&l43, &r43, &sw, &sh) || r43 - l43 < 1.0f) return;\n  const float kw = sw / (r43 - l43);\n  if (kw < 1.05f) return;\n  u32 texMask = 0; const void* tdata = nullptr; u32 tserial = 0; const Mat3x4<float>* TM[8] = {};\n  for (u32 st = 0; st < g_gxState.numTevStages && st < g_gxState.tevStages.size(); ++st) {\n    const auto& ts = g_gxState.tevStages[st];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    const auto& to = g_gxState.loadedTextures[ts.texMapId];\n    const auto ci = g_gxState.copyTextures.find(to.data);\n    if (ci == g_gxState.copyTextures.end()) return;   /* samples something that is not a capture */\n    if (tdata != nullptr && tdata != to.data) return;  /* two different captures: leave it */\n    tdata = to.data; tserial = ci->second.gc2pcSerial;\n    if (ts.texCoordId >= GX_MAX_TEXCOORD) return;\n    const auto& tcg = g_gxState.tcgs[ts.texCoordId];\n    if (tcg.type != GX_TG_MTX2x4 || tcg.src < GX_TG_TEX0 || tcg.src > GX_TG_TEX7) return;\n    const int n = tcg.src - GX_TG_TEX0;\n    const Mat3x4<float>* m = nullptr;\n    if (tcg.mtx != GX_IDENTITY) {\n      const u32 ti = (static_cast<u32>(tcg.mtx) - GX_TEXMTX0) / 3;\n      if (ti >= g_gxState.texMtxs.size()) return;\n      m = &g_gxState.texMtxs[ti];\n      if (std::fabs(m->m0[1]) > 1e-6f || std::fabs(m->m0[0]) < 1e-6f) return;   /* rotated or degenerate: leave it */\n    }\n    if ((texMask >> n & 1u) && TM[n] != m) return;\n    texMask |= 1u << n; TM[n] = m;\n  }\n  if (tdata == nullptr || texMask == 0) return;\n  const auto& vf = g_gxState.vtxFmts[g_gxState.lastVtxFmt];\n  u32 o = 0; u32 tOff[8] = {};\n  for (int i = GX_VA_PNMTXIDX; i <= GX_VA_TEX7; ++i) {\n    const auto& af = vf.attrs[i];\n    const GXAttrType at = g_gxState.vtxDesc[i];\n    if (i >= GX_VA_TEX0 && (texMask >> (i - GX_VA_TEX0) & 1u)) { if (at != GX_DIRECT) return; tOff[i - GX_VA_TEX0] = o; }\n    switch (at) {\n    case GX_DIRECT: o += comp_type_size(static_cast<GXAttr>(i), af.type) * comp_cnt_count(static_cast<GXAttr>(i), af.cnt); break;\n    case GX_INDEX8: o += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 3 : 1; break;\n    case GX_INDEX16: o += (i == GX_VA_NRM && af.cnt == GX_NRM_NBT3) ? 6 : 2; break;\n    default: break;\n    }\n  }\n  if (o != vtxSize) return;\n  float sx[4], sy[4];\n  for (u32 k = 0; k < 4; ++k) { float p[3]; if (!gc2pc_zf_vtx(d, k, vtxSize, p)) return; sx[k] = p[0]; sy[k] = p[1]; }\n  int ord[4] = {0, 1, 2, 3};\n  std::sort(ord, ord + 4, [&](int a, int b) { return sx[a] < sx[b]; });\n  if (std::fabs(sx[ord[0]] - sx[ord[1]]) > 0.5f || std::fabs(sx[ord[2]] - sx[ord[3]]) > 0.5f) return;   /* not an upright rectangle */\n  const float xL = 0.5f * (sx[ord[0]] + sx[ord[1]]), xR = 0.5f * (sx[ord[2]] + sx[ord[3]]);\n  if (xR - xL < 4.0f) return;\n  int n0 = 0; while (!(texMask >> n0 & 1u)) n0++;\n  auto tex_s = [&](u32 v, int n) -> float {\n    const auto& tf = vf.attrs[GX_VA_TEX0 + n];\n    const u32 tsz = comp_type_size(static_cast<GXAttr>(GX_VA_TEX0 + n), tf.type);\n    const uint8_t* b = d + static_cast<size_t>(v) * vtxSize + tOff[n];\n    const float s = bb_comp(b, tf.type, tf.frac, false), t = tf.cnt == GX_TEX_ST ? bb_comp(b + tsz, tf.type, tf.frac, false) : 0.0f;\n    return TM[n] ? TM[n]->m0[0] * s + TM[n]->m0[1] * t + TM[n]->m0[3] : s;\n  };\n  const float sL = 0.5f * (tex_s(ord[0], n0) + tex_s(ord[1], n0)), sR = 0.5f * (tex_s(ord[2], n0) + tex_s(ord[3], n0));\n  const float slope = (sR - sL) / (xR - xL);   /* texture s per screen pixel */\n  if (!(std::fabs(slope) > 1e-7f)) return;\n  const float x0 = xL - sL / slope;   /* where s = 0 lands on the screen */\n  /* the first quad that draws this capture (since it was made) is the reference; later ones a few pixels beside it are offsets */\n  static const void* sRefData = nullptr; static u32 sRefSerial = ~0u; static float sRefX0 = 0.f, sRefSlope = 0.f, sRefY0 = 0.f;\n  const float yT = std::min(std::min(sy[0], sy[1]), std::min(sy[2], sy[3]));\n  if (sRefData != tdata || sRefSerial != tserial || std::fabs(slope - sRefSlope) > 1e-3f * std::fabs(sRefSlope) || std::fabs(yT - sRefY0) > 4.0f) {\n    sRefData = tdata; sRefSerial = tserial; sRefX0 = x0; sRefSlope = slope; sRefY0 = yT;\n    return;\n  }\n  const float dx = x0 - sRefX0;\n  if (std::fabs(dx) < 0.05f || std::fabs(dx) > 4.0f) return;\n  const auto& vp = g_gxState.logicalViewport;\n  if (!(vp.width > 1.0f)) return;\n  const float mv = -dx * (1.0f - 1.0f / kw) * 2.0f / vp.width;   /* in clip space: the picture moves back toward the first draw */\n  g.saved = g_gxState.proj; g.on = true;\n  auto& P = g_gxState.proj;\n  P.m0[0] += mv * P.m3[0]; P.m0[1] += mv * P.m3[1]; P.m0[2] += mv * P.m3[2]; P.m0[3] += mv * P.m3[3];\n  g_gxState.dirty |= DirtyUniform;\n  static int said = 0;\n  if (said < 3) { said++; std::fprintf(stderr, \"[ws] T99z32 gc2pc_postshift: a capture drawn %.2f px beside its first draw (screen %.0f wide, 4:3 area %.0f) is moved to %.2f px\\n\", dx, sw, r43 - l43, dx / kw); }\n}\n/* gc2pc_ovlbar (T99z32, widescreen; replaces T99z31's edit of the gc2pc_ovlidx test, which made the next configure insert gc2pc_ovlidx\n * twice).  A letterbox bar exactly as wide as the 4:3 picture that starts AT the top or bottom edge (Super Mario Strikers' cut-scene\n * bars: 0..38 and 442..480 of a 640x480 camera, positions from an array, a 32x32 texture) is spread to the screen edges like the bars\n * gc2pc_ovlidx spreads (those reach past the edge).  GC2PC_NO_OVLBAR=1: off. */\nstatic void gc2pc_ovl_bar(Gc2pcProjKeep& g, const uint8_t* d, GXPrimitive prim, u32 count, u32 vtxSize) noexcept {\n  if (prim != GX_QUADS || count != 4 || vtxSize == 0 || g_gxState.projType != GX_ORTHOGRAPHIC) return;\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_OVLBAR\") != nullptr ? 1 : 0;\n  if (off) return;\n  { const GXAttrType pt = g_gxState.vtxDesc[GX_VA_POS]; if (pt != GX_INDEX8 && pt != GX_INDEX16) return; }\n  float l43, r43, sw, sh;\n  if (!gc2pc_ws_area(&l43, &r43, &sw, &sh)) return;\n  float sx[4], sy[4];\n  for (u32 k = 0; k < 4; ++k) { float p[3]; if (!gc2pc_zf_vtx(d, k, vtxSize, p)) return; sx[k] = p[0]; sy[k] = p[1]; }\n  const float L = std::min(std::min(sx[0], sx[1]), std::min(sx[2], sx[3])), R = std::max(std::max(sx[0], sx[1]), std::max(sx[2], sx[3]));\n  const float T = std::min(std::min(sy[0], sy[1]), std::min(sy[2], sy[3])), B = std::max(std::max(sy[0], sy[1]), std::max(sy[2], sy[3]));\n  const float tol = 0.02f * (r43 - l43);\n  if (std::fabs(L - l43) > tol || std::fabs(R - r43) > tol) return;   /* not exactly the width of the 4:3 picture */\n  const bool bar = (std::fabs(T) <= 0.5f && B < 0.5f * sh) || (std::fabs(B - sh) <= 0.5f && T > 0.5f * sh);   /* from the edge itself */\n  if (!bar) return;\n  for (u32 st = 0; st < g_gxState.numTevStages && st < g_gxState.tevStages.size(); ++st) {\n    const auto& ts = g_gxState.tevStages[st];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    const auto& to = g_gxState.loadedTextures[ts.texMapId];\n    if (g_gxState.copyTextures.find(to.data) != g_gxState.copyTextures.end()) return;   /* a piece of a capture: not a bar */\n    if (to.width() > 64 || to.height() > 64) return;   /* a picture: stays in the 4:3 picture */\n  }\n  const auto& vp = g_gxState.logicalViewport;\n  if (!(vp.width > 1.0f)) return;\n  const float k = sw / (r43 - l43), c = (0.5f * (l43 + r43) - vp.left) * 2.0f / vp.width - 1.0f;\n  g.saved = g_gxState.proj; g.on = true;\n  auto& P = g_gxState.proj;\n  P.m0[0] = k * P.m0[0] + c * (1.0f - k) * P.m3[0];\n  P.m0[1] = k * P.m0[1] + c * (1.0f - k) * P.m3[1];\n  P.m0[2] = k * P.m0[2] + c * (1.0f - k) * P.m3[2];\n  P.m0[3] = k * P.m0[3] + c * (1.0f - k) * P.m3[3];\n  g_gxState.dirty |= DirtyUniform;\n  static int said = 0;\n  if (said < 2) { said++; std::fprintf(stderr, \"[ws] T99z32 gc2pc_ovlbar: a letterbox bar over the 4:3 picture (%.0f..%.0f x %.0f..%.0f, screen %.0fx%.0f) is spread to the screen edges\\n\", L, R, T, B, sw, sh); }\n}\n/* gc2pc_ovlidx (T99z30, widescreen).")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_ovlidx: restored when the draw is sent */\n"
  "/* gc2pc_ovlidx: restored when the draw is sent */\n  Gc2pcProjKeep gc2pcOvlBar; gc2pc_ovl_bar(gc2pcOvlBar, vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_ovlbar */\n  Gc2pcProjKeep gc2pcPostShift; gc2pc_post_shift(gc2pcPostShift, vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_postshift */\n")

# T99z33 gc2pc_persppic (Test 159, Pokemon XD at 48:9: the main menu's cloud backdrop stopped short of both screen edges).  A
# perspective draw whose every texture is a picture of the console screen's size (not a capture) is drawn with the console's field of
# view spread over the whole width, for that draw only.  Inserted in front of T99z32's text and after its call (no earlier patch's
# text is touched).  GC2PC_NO_PERSPPIC=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_postshift (T99z32, widescreen)."
  "/* gc2pc_persppic (T99z33, widescreen).  A menu backdrop built from 3D pieces that each show part of a picture the size of the\n * console screen (Pokemon XD's main menu: three layers of 640x480 cloud pictures on strips in front of a perspective camera) only\n * reaches as far as the console's 4:3 view.  With the camera widened, the screen beyond the last strip stayed black on both sides.\n * A perspective draw whose every texture is a picture of the console screen's size (not a capture of the frame) is drawn with the\n * console's field of view spread over the whole width (the backdrop stretched to the screen edges), for that draw only.\n * GC2PC_NO_PERSPPIC=1: off. */\nstruct Gc2pcProjKeep2 {\n  bool on = false;\n  Mat4x4<float> saved;\n  ~Gc2pcProjKeep2() { if (on) { g_gxState.proj = saved; g_gxState.dirty |= DirtyUniform; } }\n};\nstatic void gc2pc_persp_pic(Gc2pcProjKeep2& g) noexcept {\n  if (g_gxState.projType != GX_PERSPECTIVE || g_gxState.numTevStages == 0) return;\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_PERSPPIC\") != nullptr ? 1 : 0;\n  if (off) return;\n  float l43, r43, sw, sh;\n  if (!gc2pc_ws_area(&l43, &r43, &sw, &sh) || r43 - l43 < 1.0f) return;\n  const float k = sw / (r43 - l43);\n  if (k < 1.05f) return;\n  int nTex = 0;\n  for (u32 st = 0; st < g_gxState.numTevStages && st < g_gxState.tevStages.size(); ++st) {\n    const auto& ts = g_gxState.tevStages[st];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    const auto& to = g_gxState.loadedTextures[ts.texMapId];\n    if (g_gxState.copyTextures.find(to.data) != g_gxState.copyTextures.end()) return;   /* a capture of the frame: not a picture */\n    const u32 w = to.width(), h = to.height();\n    if (w < 600 || w > 680 || h < 440 || h > 490) return;   /* not a picture of the console screen's size */\n    nTex++;\n  }\n  if (nTex == 0) return;\n  g.saved = g_gxState.proj; g.on = true;\n  auto& P = g_gxState.proj;\n  P.m0[0] *= k; P.m0[1] *= k; P.m0[2] *= k; P.m0[3] *= k;\n  g_gxState.dirty |= DirtyUniform;\n  static int said = 0;\n  if (said < 2) { said++; std::fprintf(stderr, \"[ws] T99z33 gc2pc_persppic: a 3D piece showing a screen-sized picture is drawn with the console's view spread over the width (x%.2f)\\n\", k); }\n}\n/* gc2pc_postshift (T99z32, widescreen).")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_postshift */\n"
  "/* gc2pc_postshift */\n  Gc2pcProjKeep2 gc2pcPerspPic; gc2pc_persp_pic(gc2pcPerspPic); /* gc2pc_persppic */\n")

# T99z34 gc2pc_capwide (Test 160, Pokemon XD at 48:9: some battle attacks put the picture in the 4:3 middle with black beside it).  A
# capture of the whole screen drawn back with the game's own (FIFO-written, so squeezed) orthographic projection over exactly the 4:3
# middle, in any primitive, gets its projection widened to the whole screen for that draw.  Inserted in front of T99z33's text and
# after its call (no earlier patch's text is touched).  GC2PC_NO_CAPWIDE=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_persppic (T99z33, widescreen)."
  "/* gc2pc_capwide (T99z34, widescreen).  A game that writes its own graphics stream (Pokemon XD) loads its 2D projection straight\n * into the XF registers; gc2pc_raw_proj squeezes every such orthographic projection into the 4:3 middle, so a capture of the whole\n * (widened) frame drawn back over the screen for a battle effect landed in the 4:3 middle with black beside it (the copy had cleared\n * the frame): the picture \"went back to 4:3\" during some attacks.  gc2pc_ovlidx / gc2pc_ovlext only take single quads.  An\n * orthographic draw of any shape that samples a capture of the whole screen and covers exactly the 4:3 middle from top to bottom\n * gets its projection widened to the whole screen, for that draw only.  GC2PC_NO_CAPWIDE=1: off. */\nstruct Gc2pcProjKeep3 {\n  bool on = false;\n  Mat4x4<float> saved;\n  ~Gc2pcProjKeep3() { if (on) { g_gxState.proj = saved; g_gxState.dirty |= DirtyUniform; } }\n};\nstatic void gc2pc_cap_wide(Gc2pcProjKeep3& g, const uint8_t* d, u32 count, u32 vtxSize) noexcept {\n  if (count < 3 || vtxSize == 0 || g_gxState.projType != GX_ORTHOGRAPHIC || g_gxState.numTevStages == 0) return;\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_CAPWIDE\") != nullptr ? 1 : 0;\n  if (off) return;\n  float l43, r43, sw, sh;\n  if (!gc2pc_ws_area(&l43, &r43, &sw, &sh) || r43 - l43 < 1.0f || sw / (r43 - l43) < 1.05f) return;\n  int nCap = 0;\n  for (u32 st = 0; st < g_gxState.numTevStages && st < g_gxState.tevStages.size(); ++st) {\n    const auto& ts = g_gxState.tevStages[st];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    const auto ci = g_gxState.copyTextures.find(g_gxState.loadedTextures[ts.texMapId].data);\n    if (ci == g_gxState.copyTextures.end()) continue;\n    if (static_cast<float>(ci->second.width) * 2.0f >= 0.9f * sw && static_cast<float>(ci->second.height) * 2.0f >= 0.9f * sh) nCap++;   /* a capture of the whole screen (or its half-size copy) */\n  }\n  if (nCap == 0) return;\n  float L = 1e9f, R = -1e9f, T = 1e9f, B = -1e9f;\n  const u32 n = count < 1024 ? count : 1024;\n  for (u32 k = 0; k < n; ++k) {\n    float p[3];\n    if (!gc2pc_zf_vtx(d, k, vtxSize, p)) return;\n    L = std::min(L, p[0]); R = std::max(R, p[0]); T = std::min(T, p[1]); B = std::max(B, p[1]);\n  }\n  const float tol = 0.02f * (r43 - l43);\n  if (std::fabs(L - l43) > tol || std::fabs(R - r43) > tol || T > 0.02f * sh || B < 0.98f * sh) return;   /* not the whole 4:3 middle */\n  const auto& vp = g_gxState.logicalViewport;\n  if (!(vp.width > 1.0f)) return;\n  const float k = sw / (r43 - l43), c = (0.5f * (l43 + r43) - vp.left) * 2.0f / vp.width - 1.0f;\n  g.saved = g_gxState.proj; g.on = true;\n  auto& P = g_gxState.proj;\n  P.m0[0] = k * P.m0[0] + c * (1.0f - k) * P.m3[0];\n  P.m0[1] = k * P.m0[1] + c * (1.0f - k) * P.m3[1];\n  P.m0[2] = k * P.m0[2] + c * (1.0f - k) * P.m3[2];\n  P.m0[3] = k * P.m0[3] + c * (1.0f - k) * P.m3[3];\n  g_gxState.dirty |= DirtyUniform;\n  static int said = 0;\n  if (said < 3) { said++; std::fprintf(stderr, \"[ws] T99z34 gc2pc_capwide: a capture of the screen drawn over the 4:3 middle (%u vertices, %.0f..%.0f x %.0f..%.0f) is spread to the screen edges\\n\", count, L, R, T, B); }\n}\n/* gc2pc_persppic (T99z33, widescreen).")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_persppic */\n"
  "/* gc2pc_persppic */\n  Gc2pcProjKeep3 gc2pcCapWide; gc2pc_cap_wide(gc2pcCapWide, vertexData.data(), vtxCount, vtxSize); /* gc2pc_capwide */\n")

# T99z35 gc2pc_tracedraws (Test 161, instrumentation): while an F12 trace is written, every draw the renderer receives is listed in
# gxtrace_draws.txt (games that write their own graphics stream, such as Pokemon XD, show only FIFO switches in gxtrace_N.txt).
# Inserted in front of T99z34's text and after its call (no earlier patch's text is touched).
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_capwide (T99z34, widescreen)."
  "/* gc2pc_tracedraws (T99z35, instrumentation).  The F12 trace (gxtrace_N.txt) lists the GX calls the game makes through the SDK;\n * a game that writes its own graphics stream (Pokemon XD) shows up there only as FIFO switches.  While an F12 trace is being\n * written, every draw the renderer receives is also listed in gxtrace_draws.txt: primitive, vertex count, camera kind, where it\n * lands on the screen and the textures it samples (C = a capture of the screen). */\nextern \"C\" volatile int g_gx_trace;\nstatic void gc2pc_trace_draw(const uint8_t* d, GXPrimitive prim, u32 count, u32 vtxSize) noexcept {\n  static FILE* f = nullptr; static unsigned lines = 0; static int was = 0;\n  const int on = g_gx_trace == 2;\n  if (!on) { if (was && f) { std::fclose(f); f = nullptr; } was = 0; return; }\n  if (!was) { was = 1; lines = 0; f = std::fopen(\"gxtrace_draws.txt\", \"w\"); }\n  if (!f || lines >= 40000) return;\n  lines++;\n  float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;\n  const u32 nv = count < 64 ? count : 64;\n  for (u32 k = 0; k < nv; ++k) { float p[3]; if (gc2pc_zf_vtx(d, k, vtxSize, p)) { x0 = std::min(x0, p[0]); x1 = std::max(x1, p[0]); y0 = std::min(y0, p[1]); y1 = std::max(y1, p[1]); } }\n  const auto& P = g_gxState.proj; const auto& vp = g_gxState.logicalViewport;\n  std::fprintf(f, \"draw prim %x n %u %s P %.4f %.4f %.4f %.4f vp %.0f,%.0f %.0fx%.0f box x %.0f..%.0f y %.0f..%.0f pos %d\", (unsigned)prim, (unsigned)count,\n               g_gxState.projType == GX_ORTHOGRAPHIC ? \"ortho\" : \"persp\", P.m0[0], P.m0[2], P.m0[3], P.m1[1], vp.left, vp.top, vp.width, vp.height, x0, x1, y0, y1, (int)g_gxState.vtxDesc[GX_VA_POS]);\n  for (u32 st = 0; st < g_gxState.numTevStages && st < g_gxState.tevStages.size(); ++st) {\n    const auto& ts = g_gxState.tevStages[st];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    const auto& to = g_gxState.loadedTextures[ts.texMapId];\n    const auto ci = g_gxState.copyTextures.find(to.data);\n    if (ci != g_gxState.copyTextures.end()) std::fprintf(f, \" t%u=capture %ux%u\", st, ci->second.width, ci->second.height);\n    else std::fprintf(f, \" t%u=%ux%u f%u\", st, to.width(), to.height(), (unsigned)to.format());\n  }\n  std::fprintf(f, \"\\n\");\n}\n/* gc2pc_capwide (T99z34, widescreen).")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_capwide */\n"
  "/* gc2pc_capwide */\n  gc2pc_trace_draw(vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_tracedraws */\n")

# T99z38 gc2pc_persppicgate (Test 164, widescreen: logos, icons and menu pictures stretched in Mario Power Tennis, Pokemon Colosseum
# and Pokemon XD by T99z33).  T99z33's spread is kept only for strips/fans/triangles (XD's cloud backdrop), not quads.
# Inserted in front of T99z35's text and after its call (no earlier patch's text is touched).  GC2PC_NO_PERSPPICGATE=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_tracedraws (T99z35, instrumentation)."
  "/* gc2pc_persppicgate (T99z38, widescreen).  T99z33 (gc2pc_persppic) spread every 3D draw whose textures are screen-sized pictures\n * over the whole width.  That was meant for Pokemon XD's cloud backdrop (strips of a 640x480 cloud picture that reach exactly the\n * edges of the console's 4:3 view), but it also caught logos, icons and menu pictures kept in screen-sized textures: the Nintendo\n * logo in XD, Mario Power Tennis' title, Pokemon Colosseum's menu pictures came out stretched four times wide.  The spread is now\n * kept only for strips, fans and triangles (the cloud pieces) at least a quarter of the 4:3 view wide; pictures drawn as quads\n * (logos, icons, menu art) and small pieces get their normal projection back.  GC2PC_NO_PERSPPICGATE=1: as in T99z33. */\nstatic void gc2pc_persppic_gate(bool& on, const Mat4x4<float>& saved, const uint8_t* d, GXPrimitive prim, u32 count, u32 vtxSize) noexcept {\n  if (!on) return;\n  static int off = -1; if (off < 0) off = std::getenv(\"GC2PC_NO_PERSPPICGATE\") != nullptr ? 1 : 0;\n  if (off) return;\n  float l43, r43, sw, sh;\n  bool keep = false;\n  if (count >= 3 && prim != GX_QUADS && static_cast<u32>(prim) != 0x88u && vtxSize != 0 && gc2pc_ws_area(&l43, &r43, &sw, &sh) && r43 - l43 >= 1.0f) {\n    const Mat4x4<float> wide = g_gxState.proj;\n    g_gxState.proj = saved;\n    float x0 = 1e30f, x1 = -1e30f; u32 got = 0;\n    const u32 nv = count < 256 ? count : 256;\n    for (u32 v = 0; v < nv; ++v) { float p[3]; if (gc2pc_zf_vtx(d, v, vtxSize, p)) { x0 = std::min(x0, p[0]); x1 = std::max(x1, p[0]); got++; } }\n    g_gxState.proj = wide;\n    keep = got >= 3 && x1 - x0 >= 0.25f * (r43 - l43);\n  }\n  if (keep) return;\n  g_gxState.proj = saved; on = false; g_gxState.dirty |= DirtyUniform;\n  static int said = 0;\n  if (said < 3) { said++; std::fprintf(stderr, \"[ws] T99z38 gc2pc_persppicgate: a screen-sized picture drawn as a %s of %u vertices is not a backdrop piece: not spread (no stretched logo)\\n\", prim == GX_QUADS ? \"quad list\" : \"mesh\", (unsigned)count); }\n}\n/* gc2pc_tracedraws (T99z35, instrumentation).")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "gc2pc_trace_draw(vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_tracedraws */\n"
  "gc2pc_trace_draw(vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_tracedraws */\n  gc2pc_persppic_gate(gc2pcPerspPic.on, gc2pcPerspPic.saved, vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_persppicgate */\n")

# T99z41 gc2pc_persppichd (Test 167, Paper Mario TTYD with its texture pack at 48:9: character pieces stretched when the camera
# zoomed in).  T99z33 judged "screen-sized picture" by the texture size the renderer gets, which is the texture pack's size; the
# console size is now asked from gx_wrap.cpp.  Inserted in front of T99z38's text and after its call (no earlier patch's text is
# touched).  GC2PC_NO_PERSPPICHD=1: off.
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "/* gc2pc_persppicgate (T99z38, widescreen)."
  "/* gc2pc_persppichd (T99z41, widescreen).  T99z33 (gc2pc_persppic) tells a screen-sized picture by its texture's size.  A\n * texture-pack picture comes at the pack's size (Paper Mario's pack draws a 152x120 character piece from a 608x480 picture), so\n * character pieces counted as screen-sized pictures; once the camera zoomed in far enough for T99z38's quarter-width test, they were\n * stretched four times wide.  gx_wrap.cpp keeps the console size of every pack picture (gc2pc_tex_console_size); a draw whose pack\n * picture replaces a texture that is not of the console screen's size gets its normal projection back.  GC2PC_NO_PERSPPICHD=1: off. */\nextern \"C\" int gc2pc_tex_console_size(const void* data, unsigned w, unsigned h, unsigned* cw, unsigned* ch);\nstatic void gc2pc_persppic_hd(bool& on, const Mat4x4<float>& saved) noexcept {\n  if (!on) return;\n  for (u32 st = 0; st < g_gxState.numTevStages && st < g_gxState.tevStages.size(); ++st) {\n    const auto& ts = g_gxState.tevStages[st];\n    if (ts.texMapId >= GX_MAX_TEXMAP) continue;\n    const auto& to = g_gxState.loadedTextures[ts.texMapId];\n    unsigned cw = 0, ch = 0;\n    if (!gc2pc_tex_console_size(to.data, to.width(), to.height(), &cw, &ch)) continue;\n    if (cw >= 600 && cw <= 680 && ch >= 440 && ch <= 490) continue;   /* the console texture is screen-sized too */\n    g_gxState.proj = saved; on = false; g_gxState.dirty |= DirtyUniform;\n    static int said = 0;\n    if (said < 3) { said++; std::fprintf(stderr, \"[ws] T99z41 gc2pc_persppichd: a %ux%u texture-pack picture replaces a %ux%u texture: not a screen-sized picture, not spread\\n\", (unsigned)to.width(), (unsigned)to.height(), cw, ch); }\n    return;\n  }\n}\n/* gc2pc_persppicgate (T99z38, widescreen).")
gc2pc_su_patch("${aurora_SOURCE_DIR}/lib/gx/command_processor.cpp"
  "gc2pc_persppic_gate(gc2pcPerspPic.on, gc2pcPerspPic.saved, vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_persppicgate */\n"
  "gc2pc_persppic_gate(gc2pcPerspPic.on, gc2pcPerspPic.saved, vertexData.data(), prim, vtxCount, vtxSize); /* gc2pc_persppicgate */\n  gc2pc_persppic_hd(gc2pcPerspPic.on, gc2pcPerspPic.saved); /* gc2pc_persppichd */\n")

# T99z17 gc2pc_programs: programs the disc starts besides its own (tools/programs.py) are translated into prog<k>/ with their own
# symbol prefix and linked into the same exe; prog_desc.c / programs.c describe them to the runtime (recomp/progsw.h).
file(GLOB TTYD_PROG_SRCS "${TTYD_GEN_DIR}/prog[0-9]*/*.c")
file(GLOB TTYD_PROG_IMGS "${TTYD_GEN_DIR}/prog[0-9]*/prog[0-9]*.img")
add_library(ttyd_core STATIC ${TTYD_FUNCS} ${TTYD_PROG_SRCS} "${TTYD_GEN_DIR}/prog_desc.c" "${TTYD_GEN_DIR}/programs.c"
  "${TTYD_GEN_DIR}/func_table.c" "${TTYD_GEN_DIR}/modules.c" "${TTYD_GEN_DIR}/hle_stubs.c"
  runtime/rt.c runtime/hw.c runtime/n64/n64rt.c
  runtime/hle/os.c runtime/hle/thread.c runtime/hle/vi_dvd_pad.c runtime/hle/lowmem.c runtime/hle/card.c runtime/hle/audio.c runtime/hle/dsp_mix.c runtime/hle/dsp_zelda.cpp runtime/hle/dsp_ax.cpp runtime/hle/extra.c runtime/hle/gbplayer.c runtime/hle/gbalib.c)
target_include_directories(ttyd_core PUBLIC "${TTYD_GEN_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/recomp" "${CMAKE_CURRENT_SOURCE_DIR}/runtime/hle" "${CMAKE_CURRENT_SOURCE_DIR}/runtime")
if (MSVC)
  target_compile_options(ttyd_core PRIVATE /W0 /O2 /clang:-fno-strict-aliasing)
else ()
  target_compile_options(ttyd_core PRIVATE -w -O1 -fno-strict-aliasing)
endif ()

# ---- T99z98 gc2pc_retroach: RetroAchievements' own library, rcheevos v12.5.0 (runtime/rcheevos, MIT licence) ----
file(GLOB GC2PC_RCHEEVOS_SRC
  "${CMAKE_CURRENT_SOURCE_DIR}/runtime/rcheevos/src/*.c" "${CMAKE_CURRENT_SOURCE_DIR}/runtime/rcheevos/src/rapi/*.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/runtime/rcheevos/src/rcheevos/*.c" "${CMAKE_CURRENT_SOURCE_DIR}/runtime/rcheevos/src/rhash/*.c")
add_library(gc2pc_rcheevos STATIC ${GC2PC_RCHEEVOS_SRC})
target_include_directories(gc2pc_rcheevos PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/runtime/rcheevos/include")
target_compile_definitions(gc2pc_rcheevos PRIVATE RC_HASH_NO_ENCRYPTED)
if (WIN32)
  target_compile_definitions(gc2pc_rcheevos PRIVATE _CRT_SECURE_NO_WARNINGS)
endif ()
if (MSVC)
  target_compile_options(gc2pc_rcheevos PRIVATE /w)
else ()
  target_compile_options(gc2pc_rcheevos PRIVATE -w)
endif ()

# ---- GX bridge + Aurora frontend (C++) ----
add_executable(ttyd
  runtime/gx/gx_wrap.cpp runtime/gx/hd_tex.cpp runtime/platform_aurora.cpp runtime/win_restart.cpp runtime/launcher.cpp runtime/main_aurora.cpp
  runtime/achievements.cpp)
target_link_libraries(ttyd PRIVATE gc2pc_rcheevos)
target_include_directories(ttyd PRIVATE runtime runtime/gx runtime/hle recomp "${TTYD_GEN_DIR}" "${aurora_SOURCE_DIR}/lib")
target_link_libraries(ttyd PRIVATE ttyd_core aurora::core aurora::gx aurora::pad aurora::si aurora::vi aurora::thp aurora::main)
if (TARGET imgui_headers)
  target_link_libraries(ttyd PRIVATE imgui_headers)
endif ()
if (TARGET imgui)
  target_link_libraries(ttyd PRIVATE imgui)
endif ()
set(GAME_EXE_NAME "game" CACHE STRING "name of the produced executable")
set_target_properties(ttyd PROPERTIES OUTPUT_NAME "${GAME_EXE_NAME}")
target_compile_definitions(ttyd PRIVATE GAME_NAME="${GAME_EXE_NAME}")
# the game's display name (window title, settings menu); written to a header so names with spaces/apostrophes are safe
set(GAME_TITLE "${GAME_EXE_NAME}" CACHE STRING "display name of the game (window title)")
string(REPLACE "\\" "\\\\" _gt "${GAME_TITLE}")
string(REPLACE "\"" "\\\"" _gt "${_gt}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/game_title.h.tmp" "#define GAME_TITLE \"${_gt}\"\n")
file(COPY_FILE "${CMAKE_CURRENT_BINARY_DIR}/game_title.h.tmp" "${CMAKE_CURRENT_BINARY_DIR}/game_title.h" ONLY_IF_DIFFERENT)
target_include_directories(ttyd PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if (WIN32)
  target_compile_definitions(ttyd PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_link_libraries(ttyd PRIVATE dbghelp winhttp)   # winhttp: RetroAchievements (T99z98)
  target_compile_options(ttyd PRIVATE /Z7)
  target_link_options(ttyd PRIVATE /DEBUG)
  target_link_options(ttyd PRIVATE /STACK:67108864)       # deep recompiled call chains: 64 MB main stack
endif ()

# copy Dawn/SDL DLLs next to the executable, plus the translated image and default settings
add_custom_command(TARGET ttyd POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${TTYD_GEN_DIR}/ttyd.img" "$<TARGET_FILE_DIR:ttyd>/ttyd.img"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/ttyd.ini" "$<TARGET_FILE_DIR:ttyd>/${GAME_EXE_NAME}.ini")
foreach (_img ${TTYD_PROG_IMGS})   # T99z17: each inner program's memory image next to the exe
  get_filename_component(_imgn "${_img}" NAME)
  add_custom_command(TARGET ttyd POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_img}" "$<TARGET_FILE_DIR:ttyd>/${_imgn}")
endforeach ()
add_custom_command(TARGET ttyd POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:ttyd> $<TARGET_FILE_DIR:ttyd>
  COMMAND_EXPAND_LISTS)
