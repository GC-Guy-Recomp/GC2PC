  if (gc2pcZt) { /* gc2pc_ztexpx: the Z texture's depth is the depth the pixel stores */
    const std::string gc2pcZd = UseReversedZ ? "1.0 - gc2pc_zt" : "gc2pc_zt";
    if (fragmentOutput.empty()) {
      fragmentOutput = "\nstruct Gc2pcZtOutput {\n    @location(0) color: vec4f,\n    @builtin(frag_depth) depth: f32,\n};\n";
      fragmentOutputType = "Gc2pcZtOutput"sv;
      fragmentReturn = fmt::format("\n    return Gc2pcZtOutput(prev, {});", gc2pcZd);
    } else {
      const auto gc2pcEnd = fragmentOutput.rfind("};");
      if (gc2pcEnd != std::string::npos) {
        fragmentOutput.insert(gc2pcEnd, "    @builtin(frag_depth) depth: f32,\n");
      }
      if (dstAlphaMode == DstAlphaMode::DualSource) {
        fragmentReturn = fmt::format("\n    return FragmentOutput(vec4f(prev.rgb, 1.0), prev, {});", gc2pcZd);
      } else {
        const auto gc2pcRet = fragmentReturn.rfind("\n    return out;");
        if (gc2pcRet != std::string::npos) {
          fragmentReturn.insert(gc2pcRet, fmt::format("\n    out.depth = {};", gc2pcZd));
        }
      }
    }
  }
