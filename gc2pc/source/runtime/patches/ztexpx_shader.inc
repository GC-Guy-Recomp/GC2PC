  // T99z4 gc2pc_ztexpx: GXSetZTexture per pixel (inserted into lib/gx/shader.cpp before the fog block).  With a Z texture on, the
  // depth a pixel stores - and the depth its fog is computed from - comes from the texture the last TEV stage fetches: Z8 = the
  // texel's alpha/intensity, Z16 = I + 256 A, Z24X8 = R << 16 | G << 8 | B (as Dolphin), plus the bias; REPLACE uses it as is, ADD
  // adds it to the interpolated depth.  The renderer ignored the Z texture (Aurora's GXSetZTexture was empty; the runtime only faked
  // a texture holding one value, Mario Kart: Double Dash's depth clear).  Madagascar restores each quarter's depth from a Z24X8
  // copy this way and turns it into fog for its depth of field; without it the blur weights came out of the quad's own depth.
  bool gc2pcZt = false;
  if (config.gc2pcZtOp != 0 && config.tevStageCount > 0) {
    const u32 gc2pcZi = config.tevStageCount - 1;
    const auto& gc2pcZs = config.tevStages[gc2pcZi];
    if (gc2pcZs.texMapId != GX_TEXMAP_NULL && gc2pcZs.texCoordId != GX_TEXCOORD_NULL) {
      static constexpr std::string_view gc2pcZw[3] = {"vec4f(0.0, 0.0, 0.0, 1.0)", "vec4f(1.0, 0.0, 0.0, 256.0)",
                                                      "vec4f(65536.0, 256.0, 1.0, 0.0)"};
      fragmentFn += fmt::format("\n    // gc2pc_ztexpx: depth from the last stage's texture"
                                "\n    var gc2pc_zt = dot(round(clamp(sampled{}, vec4f(0.0), vec4f(1.0)) * 255.0), {}) + {}.0;",
                                gc2pcZi, gc2pcZw[config.gc2pcZtFmt > 2 ? 2 : config.gc2pcZtFmt], config.gc2pcZtBias & 0xFFFFFFu);
      if (config.gc2pcZtOp == 1) {
        fragmentFn += fmt::format("\n    gc2pc_zt += round({} * 16777215.0);", UseReversedZ ? "(1.0 - in.pos.z)" : "in.pos.z");
      }
      fragmentFn += "\n    gc2pc_zt = clamp(gc2pc_zt, 0.0, 16777215.0) / 16777215.0;";
      gc2pcZt = true;
    }
  }
