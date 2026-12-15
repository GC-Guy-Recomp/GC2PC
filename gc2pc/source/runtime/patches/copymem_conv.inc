// T99z4 gc2pc_copymem: composing a texture from the EFB copies in its memory (see runtime/patches/copymem_tex.inc).  Each step
// draws a rectangle of one source texture into a rectangle of the destination (the rest of the destination is kept), at the start
// of the render pass whose draws read the result - after every copy made before them, as on the console.
static constexpr std::string_view Gc2pcStitchShader = R"(
@group(0) @binding(0) var st_samp: sampler;
@group(0) @binding(1) var st_src: texture_2d<f32>;
struct StitchRects {
    dst: vec4f,
    src: vec4f,
};
@group(0) @binding(2) var<uniform> st_r: StitchRects;

var<private> st_pos: array<vec2f, 3> = array(
    vec2f(-1.0, 1.0),
    vec2f(-1.0, -3.0),
    vec2f(3.0, 1.0),
);

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4f {
    return vec4f(st_pos[vi], 0.0, 1.0);
}

@fragment fn fs_main(@builtin(position) pos: vec4f) -> @location(0) vec4f {
    let t = (pos.xy - st_r.dst.xy) / max(st_r.dst.zw, vec2f(1.0));
    let px = st_r.src.xy + t * st_r.src.zw;
    let uv = px / vec2f(textureDimensions(st_src));
    return textureSampleLevel(st_src, st_samp, uv, 0.0);
}
)";
static wgpu::BindGroupLayout g_gc2pcStitchLayout;
static absl::flat_hash_map<wgpu::TextureFormat, wgpu::RenderPipeline> g_gc2pcStitchPipelines;

static const wgpu::RenderPipeline& gc2pc_stitch_pipeline(wgpu::TextureFormat format) {
  if (!g_gc2pcStitchLayout) {
    static constexpr std::array entries{
        wgpu::BindGroupLayoutEntry{
            .binding = 0,
            .visibility = wgpu::ShaderStage::Fragment,
            .sampler = wgpu::SamplerBindingLayout{.type = wgpu::SamplerBindingType::Filtering},
        },
        wgpu::BindGroupLayoutEntry{
            .binding = 1,
            .visibility = wgpu::ShaderStage::Fragment,
            .texture = wgpu::TextureBindingLayout{.sampleType = wgpu::TextureSampleType::Float,
                                                  .viewDimension = wgpu::TextureViewDimension::e2D},
        },
        wgpu::BindGroupLayoutEntry{
            .binding = 2,
            .visibility = wgpu::ShaderStage::Fragment,
            .buffer = wgpu::BufferBindingLayout{.type = wgpu::BufferBindingType::Uniform},
        },
    };
    const wgpu::BindGroupLayoutDescriptor layoutDescriptor{
        .label = "gc2pc copy memory bind group layout",
        .entryCount = entries.size(),
        .entries = entries.data(),
    };
    g_gc2pcStitchLayout = g_device.CreateBindGroupLayout(&layoutDescriptor);
  }
  auto& pipeline = g_gc2pcStitchPipelines[format];
  if (!pipeline) {
    const std::string source{Gc2pcStitchShader};
    const wgpu::ShaderSourceWGSL wgslSource{wgpu::ShaderSourceWGSL::Init{.code = source.c_str()}};
    const wgpu::ShaderModuleDescriptor moduleDescriptor{.nextInChain = &wgslSource, .label = "gc2pc copy memory"};
    const auto module = g_device.CreateShaderModule(&moduleDescriptor);
    const std::array colorTargets{wgpu::ColorTargetState{.format = format}};
    const wgpu::FragmentState fragmentState{
        .module = module,
        .entryPoint = "fs_main",
        .targetCount = colorTargets.size(),
        .targets = colorTargets.data(),
    };
    const wgpu::PipelineLayoutDescriptor pipelineLayoutDescriptor{
        .bindGroupLayoutCount = 1,
        .bindGroupLayouts = &g_gc2pcStitchLayout,
    };
    const auto pipelineLayout = g_device.CreatePipelineLayout(&pipelineLayoutDescriptor);
    const wgpu::RenderPipelineDescriptor pipelineDescriptor{
        .label = "gc2pc copy memory",
        .layout = pipelineLayout,
        .vertex = wgpu::VertexState{.module = module, .entryPoint = "vs_main"},
        .primitive = wgpu::PrimitiveState{.topology = wgpu::PrimitiveTopology::TriangleList},
        .fragment = &fragmentState,
    };
    pipeline = g_device.CreateRenderPipeline(&pipelineDescriptor);
  }
  return pipeline;
}

void gc2pc_stitch_run(const wgpu::CommandEncoder& cmd, const std::vector<Gc2pcStitchOp>& ops) {
  for (const auto& op : ops) {
    if (!op.src || !op.dst || !op.src->sampleTextureView || !op.dst->attachmentTextureView) {
      continue;
    }
    const auto& pipeline = gc2pc_stitch_pipeline(op.dst->format);
    if (!pipeline) {
      continue;
    }
    const float rects[8] = {op.dstRect[0], op.dstRect[1], op.dstRect[2], op.dstRect[3],
                            op.srcRect[0], op.srcRect[1], op.srcRect[2], op.srcRect[3]};
    const wgpu::BufferDescriptor bufferDescriptor{
        .label = "gc2pc copy memory rects",
        .usage = wgpu::BufferUsage::Uniform,
        .size = sizeof(rects),
        .mappedAtCreation = true,
    };
    const auto buffer = g_device.CreateBuffer(&bufferDescriptor);
    std::memcpy(buffer.GetMappedRange(), rects, sizeof(rects));
    buffer.Unmap();
    const bool sameSize = std::fabs(op.dstRect[2] - op.srcRect[2]) < 0.5f && std::fabs(op.dstRect[3] - op.srcRect[3]) < 0.5f;
    const std::array bindGroupEntries{
        wgpu::BindGroupEntry{.binding = 0, .sampler = sameSize ? g_nearestSampler : g_linearSampler},
        wgpu::BindGroupEntry{.binding = 1, .textureView = op.src->sampleTextureView},
        wgpu::BindGroupEntry{.binding = 2, .buffer = buffer, .offset = 0, .size = sizeof(rects)},
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .layout = g_gc2pcStitchLayout,
        .entryCount = bindGroupEntries.size(),
        .entries = bindGroupEntries.data(),
    };
    const auto bindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);
    const std::array colorAttachments{
        wgpu::RenderPassColorAttachment{
            .view = op.dst->attachmentTextureView,
            .loadOp = op.clear ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load,
            .storeOp = wgpu::StoreOp::Store,
            .clearValue = {0.0, 0.0, 0.0, 0.0},
        },
    };
    const wgpu::RenderPassDescriptor renderPassDescriptor{
        .label = "gc2pc copy memory",
        .colorAttachmentCount = colorAttachments.size(),
        .colorAttachments = colorAttachments.data(),
    };
    const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
    const u32 tw = op.dst->size.width, th = op.dst->size.height;
    const u32 x0 = static_cast<u32>(std::clamp(op.dstRect[0], 0.f, static_cast<float>(tw)));
    const u32 y0 = static_cast<u32>(std::clamp(op.dstRect[1], 0.f, static_cast<float>(th)));
    const u32 x1 = static_cast<u32>(std::clamp(op.dstRect[0] + op.dstRect[2], 0.f, static_cast<float>(tw)));
    const u32 y1 = static_cast<u32>(std::clamp(op.dstRect[1] + op.dstRect[3], 0.f, static_cast<float>(th)));
    if (x1 > x0 && y1 > y0) {
      pass.SetPipeline(pipeline);
      pass.SetBindGroup(0, bindGroup);
      pass.SetScissorRect(x0, y0, x1 - x0, y1 - y0);
      pass.Draw(3);
    }
    pass.End();
  }
}
