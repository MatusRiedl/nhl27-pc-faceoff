// Part of VulkanHarness (ShaderRecompilerComputeTests.cpp): KYTY_HAIR_GLASS, shader/recompiler/HairGlass.h.

// Hair drawn after the panes in front of it looks as if it had been drawn before them. Hair in front of
// the glass, in another target or in a frame without glass stays exactly as it is.
void CheckHairGlass() {
  using ShaderRecompiler::HairGlassRole;
  using Rgb = std::array<float, 3>;
  using Area = std::array<int, 4>; // left, top, right, bottom
  constexpr const char *name = "HairGlass";
  constexpr uintptr_t base = 0x0000000206000000ull;
  constexpr uint64_t allocation_size = 0x80000;
  constexpr uint64_t solid_address = base + 0x50000;
  constexpr u32 scene_edge = 32;
  struct Target {
    uint64_t address;
    u32 edge;
  };
  constexpr Target scene{base, scene_edge};
  constexpr Target other{base + 0x10000, scene_edge};
  constexpr std::array<float, 4> background{0.6f, 0.3f, 0.9f, 1.0f};

  EnsureRuntimeContext();
  int64_t direct_offset = -1;
  Require(name, "direct allocation",
          Libs::LibKernel::Memory::KernelAllocateDirectMemory(
              0, Libs::LibKernel::Memory::KernelGetDirectMemorySize(),
              allocation_size, 0x10000, 0, &direct_offset) == 0,
          "direct-memory allocation failed");
  void *mapped = reinterpret_cast<void *>(base);
  Require(name, "direct mapping",
          Libs::LibKernel::Memory::KernelMapDirectMemory(
              &mapped, allocation_size, 0x3, 0x10, direct_offset, 0x10000) == 0 &&
              mapped == reinterpret_cast<void *>(base),
          "fixed mapping failed");
  std::memset(mapped, 0, allocation_size);
  auto *memory = static_cast<float *>(mapped);
  std::fill_n(memory + (solid_address - base) / 4, 0x10000 / 4, 0.5f);

  // Guest code is known by its address, so it stays where it was registered.
  static std::deque<std::vector<u32>> codes;
  static ShaderUserData vertex_user_data{};
  const auto add_code = [&](std::vector<u32> code, Prospero::ShaderBinaryType type, HairGlassRole role) {
    AppendEnd(&code);
    codes.push_back(std::move(code));
    const auto &kept = codes.back();
    const auto address = reinterpret_cast<uint64_t>(kept.data());
    const auto bytes = static_cast<u32>(kept.size() * sizeof(u32));
    ShaderMapUserData(address,
        {.type = type,
         .user_data = type == Prospero::ShaderBinaryType::kGs ? &vertex_user_data : nullptr,
         .code_size_bytes = bytes});
    if (role != HairGlassRole::None) {
      ShaderRecompiler::SetHairGlassRoleForTest(XXH3_64bits(kept.data(), bytes), role);
    }
    return address;
  };
  // A triangle over the whole target at one depth, in one color.
  struct Layer {
    float depth;
    Rgb color;
    float alpha;
    std::optional<Rgb> through; // second blend source: the panes
    HairGlassRole role;
    bool kill = false;
    uint64_t vertex = 0;
    std::array<uint64_t, 2> pixel{}; // without and with the role
  };
  const auto make = [&](Layer layer) {
    std::vector<u32> vertex;
    AppendVMovLiteral(&vertex, 1, 0xbf800000u);
    AppendVMovLiteral(&vertex, 2, 0x40400000u);
    vertex.push_back(EncodeVopc(0xc2, InlineU32(1), 5));
    vertex.push_back(EncodeVop2(0x01, 3, Vgpr(1), 2));
    vertex.push_back(EncodeVopc(0xc2, InlineU32(2), 5));
    vertex.push_back(EncodeVop2(0x01, 4, Vgpr(1), 2));
    AppendVMovLiteral(&vertex, 0, std::bit_cast<u32>(layer.depth));
    AppendVMovLiteral(&vertex, 6, 0x3f800000u);
    vertex.push_back(EncodeExp0(0x0c, 0xf));
    vertex.push_back(EncodeExp1(3, 4, 0, 6));
    layer.vertex = add_code(std::move(vertex), Prospero::ShaderBinaryType::kGs, HairGlassRole::None);
    for (u32 with_role = 0; with_role < 2; with_role++) {
      std::vector<u32> code;
      if (with_role == 0) {
        code.push_back(EncodeSopp(0)); // the same shader under another hash
      }
      for (u32 component = 0; component < 4; component++) {
        AppendVMovLiteral(&code, 8 + component,
                          std::bit_cast<u32>(component < 3 ? layer.color[component] : layer.alpha));
        if (layer.through) {
          AppendVMovLiteral(&code, 12 + component,
                            std::bit_cast<u32>(component < 3 ? (*layer.through)[component] : 1.0f));
        }
      }
      if (layer.kill) {
        code.push_back(EncodeSop1(0x04, 126, InlineU32(0)));
      }
      const bool dual = layer.through.has_value();
      code.push_back(EncodeExp0(0, 0xf, !dual, false, !dual));
      code.push_back(EncodeExp1(8, 9, 10, 11));
      if (dual) {
        code.push_back(EncodeExp0(1, 0xf, true, false, true));
        code.push_back(EncodeExp1(12, 13, 14, 15));
      }
      layer.pixel[with_role] = add_code(std::move(code), Prospero::ShaderBinaryType::kPs,
                                        with_role != 0 ? layer.role : HairGlassRole::None);
    }
    return layer;
  };
  const auto far_pane = make({0.10f, {0.20f, 0.00f, 0.10f}, 1.0f, Rgb{0.5f, 0.6f, 0.7f}, HairGlassRole::Glass});
  const auto pane = make({0.30f, {0.05f, 0.10f, 0.15f}, 1.0f, Rgb{0.7f, 0.8f, 0.9f}, HairGlassRole::Glass});
  const auto print = make({0.31f, {0.30f, 0.10f, 0.20f}, 0.5f, {}, HairGlassRole::Glass});
  const auto front_pane = make({0.90f, {0.05f, 0.10f, 0.15f}, 1.0f, Rgb{0.7f, 0.8f, 0.9f}, HairGlassRole::Glass});
  const auto killed_pane = make({0.30f, {0.05f, 0.10f, 0.15f}, 1.0f, Rgb{0.7f, 0.8f, 0.9f}, HairGlassRole::Glass, true});
  const auto hair = make({0.20f, {0.20f, 0.15f, 0.10f}, 0.6f, {}, HairGlassRole::Hair});
  const auto near_hair = make({0.95f, {0.20f, 0.15f, 0.10f}, 0.6f, {}, HairGlassRole::Hair});

  {
    RenderContext context(m_runtime_context);
    auto &scheduler = context.GetCommandScheduler();
    auto &executor = context.GetRenderExecutor();
    auto &cache = context.GetTextureCache();
    HW::Context registers{};
    HW::UserConfig user_config{};
    HW::Shader shaders{};
    scheduler.Begin(registers, user_config, shaders);
    context.MapMemory(base, allocation_size);

    u32 wave = 32;
    auto order = Prospero::ChannelOrder::kStandard;
    const auto bind_target = [&](const Target &target) {
      const auto edge = static_cast<int>(target.edge);
      const auto half = static_cast<float>(target.edge) / 2.0f;
      registers.Reset();
      registers.SetViewportTransformControl(0x300);
      registers.SetClipControl({.dx_clip_space = true});
      registers.SetViewportScaleOffset(0, half, half, half, half, 1, 0);
      registers.SetViewportZMax(0, 1);
      registers.SetScreenScissor(0, 0, edge, edge);
      registers.SetWindowScissor(0, 0, edge, edge, false);
      registers.SetGenericScissor(0, 0, edge, edge, false);
      registers.SetViewportScissor(0, 0, 0, edge, edge, false);
      registers.SetRenderTargetMask(0xf);
      registers.SetShaderMask(0xf);
      registers.SetTargetOutputMode(0, 4);
      registers.SetColorBase(0, {.addr = target.address});
      registers.SetColorInfo(0,
          {.format = Prospero::ChannelLayout::k32_32_32_32,
           .channel_type = Prospero::ChannelType::kFloat,
           .channel_order = order});
      registers.SetColorAttrib2(0, {.height = target.edge - 1, .width = target.edge - 1});
      registers.SetColorAttrib3(0, {.tile_mode = Prospero::TileMode::kLinear, .dimension = 1});
    };
    struct Step {
      const Layer *layer;
      bool with_role;
      Area area;
      bool depth_test = false; // against a wall at depth 0.5
      const Target *target = nullptr;
    };
    const auto draw = [&](const Target &target, const Step &step) {
      const auto &layer = *step.layer;
      const bool dual = layer.through.has_value();
      bind_target(target);
      registers.SetGenericScissor(step.area[0], step.area[1], step.area[2], step.area[3], false);
      registers.SetPsInControl(wave == 32 ? 0x8000 : 0);
      registers.SetDepthShaderControl({.shader_kill_enable = layer.kill});
      if (dual) {
        registers.SetShaderMask(0xff);
        registers.SetTargetOutputMode(1, 4);
      }
      HW::BlendControl blend{};
      blend.enable = true;
      blend.color_srcblend = blend.alpha_srcblend = static_cast<uint8_t>(Prospero::BlendFactor::kOne);
      blend.color_destblend = blend.alpha_destblend = static_cast<uint8_t>(
          dual ? Prospero::BlendFactor::kSrc1Color : Prospero::BlendFactor::kOneMinusSrcAlpha);
      registers.SetBlendControl(0, blend);
      if (step.depth_test) {
        HW::DepthRenderTarget wall{};
        wall.z_info.format = Prospero::DepthFormat::kZ32F;
        wall.z_read_base_addr = wall.z_write_base_addr = solid_address;
        wall.size = {static_cast<uint16_t>(target.edge - 1), static_cast<uint16_t>(target.edge - 1), true};
        registers.SetDepthRenderTarget(wall);
        registers.SetDepthControl({.z_enable = true, .zfunc = static_cast<uint8_t>(vk::CompareOp::eGreaterOrEqual)});
      }
      shaders.SetEsShaderBase(layer.vertex);
      shaders.SetGsShaderResource2({});
      shaders.SetPsShaderBase(layer.pixel[step.with_role ? 1 : 0]);
      shaders.SetPsShaderResource2({});
      user_config.SetPrimitiveType(Prospero::PrimitiveType::kTriList);
      Require(name, "draw",
              RenderExecutorTestAccess::DrawAuto(executor, scheduler.Current(),
                                                 {.vertex_count = 3, .instance_count = 1}),
              "a layer was not drawn");
    };
    // One frame: the steps over the background, read back from `shown`.
    const auto picture = [&](const Target &shown, const std::vector<Step> &steps) {
      bind_target(shown);
      RenderColorInfo color{};
      RenderExecutorTestAccess::ResolveRenderColorTarget(executor, scheduler.Current(), color, 0);
      vk::ClearValue clear{};
      clear.color.float32 = background;
      TextureCacheTestAccess::ClearImage(cache, scheduler.Current(), color.image_id,
                                         {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}, clear);
      for (const auto &step : steps) {
        draw(step.target != nullptr ? *step.target : shown, step);
      }
      auto texels = ReadCachedTexel(name, context, color.image_id, {}, {shown.edge, shown.edge, 1});
      executor.OnGuestFlip();
      return texels;
    };
    // The first pixel whose color is further apart than `limit`; empty when there is none.
    const auto difference = [](const std::vector<u32> &actual, const std::vector<u32> &expected, u32 edge, float limit) {
      Require(name, "picture size", actual.size() == expected.size() && actual.size() == size_t{edge} * edge * 4,
              "the pictures have different sizes");
      for (size_t i = 0; i < actual.size(); i++) {
        const auto a = std::bit_cast<float>(actual[i]), b = std::bit_cast<float>(expected[i]);
        if (i % 4 != 3 && !(std::abs(a - b) <= limit)) {
          return "x=" + std::to_string(i / 4 % edge) + " y=" + std::to_string(i / 4 / edge) + " channel " +
                 std::to_string(i % 4) + ": " + std::to_string(a) + " instead of " + std::to_string(b);
        }
      }
      return std::string();
    };
    const auto check = [&](const char *step, const std::vector<u32> &actual, const std::vector<u32> &expected,
                           const Target &target, float limit) {
      const auto text = difference(actual, expected, target.edge, limit);
      Require(name, step, text.empty(), "wave" + std::to_string(wave) + " order " +
                                            std::to_string(static_cast<u32>(order)) + " " + text);
    };
    constexpr Area full{0, 0, 32, 32}, left{0, 0, 16, 32}, top{0, 0, 32, 16};
    // Half floats hold the haze and the transmittance.
    constexpr float rounding = 0.002f;

    for (const auto &[tested_wave, tested_order] :
         {std::pair{32u, Prospero::ChannelOrder::kStandard}, {64u, Prospero::ChannelOrder::kStandard},
          {64u, Prospero::ChannelOrder::kAlt}}) {
      wave = tested_wave;
      order = tested_order;
      const auto plain_hair = picture(scene, {{&hair, false, full}});

      // Four quarters: behind no pane but the far one, behind the pane, behind the print, behind both.
      const auto expected = picture(scene, {{&far_pane, false, full}, {&hair, false, full},
                                            {&pane, false, left}, {&print, false, top}});
      const auto wrong_order = picture(scene, {{&far_pane, false, full}, {&pane, false, left},
                                               {&print, false, top}, {&hair, false, full}});
      Require(name, "the wrong order shows", !difference(wrong_order, expected, scene_edge, 0.05f).empty(),
              "the pictures of both orders are the same, so this test proves nothing");
      for (u32 frame = 0; frame < 2; frame++) {
        check("hair behind panes",
              picture(scene, {{&far_pane, true, full}, {&pane, true, left}, {&print, true, top}, {&hair, true, full}}),
              expected, scene, rounding);
      }
      // The list has no order: the nearer pane may have been drawn first.
      check("panes in any order",
            picture(scene, {{&print, true, full}, {&pane, true, full}, {&hair, true, full}}),
            [&] {
              // D * (1 - a) + (T * C + a * H) over the picture of the panes, as the game drew them.
              auto texels = picture(scene, {{&print, false, full}, {&pane, false, full}});
              const auto mapping = TextureGetRenderTargetFormat(Prospero::ChannelLayout::k32_32_32_32,
                                                                Prospero::ChannelType::kFloat, order).export_mapping;
              for (size_t i = 0; i < texels.size(); i++) {
                const auto channel = mapping.Map(static_cast<u32>(i % 4));
                if (channel == 3) continue;
                const float t = (1.0f - print.alpha) * (*pane.through)[channel];
                const float h = print.color[channel] + (1.0f - print.alpha) * pane.color[channel];
                texels[i] = std::bit_cast<u32>(std::bit_cast<float>(texels[i]) * (1.0f - hair.alpha) +
                                               t * hair.color[channel] + hair.alpha * h);
              }
              return texels;
            }(),
            scene, rounding);
      check("panes keep their picture",
            picture(scene, {{&far_pane, true, full}, {&pane, true, left}, {&print, true, top}}),
            picture(scene, {{&far_pane, false, full}, {&pane, false, left}, {&print, false, top}}), scene, 0.0f);
      check("hair in front of the glass",
            picture(scene, {{&far_pane, true, full}, {&pane, true, left}, {&print, true, top}, {&near_hair, true, full}}),
            picture(scene, {{&far_pane, false, full}, {&pane, false, left}, {&print, false, top}, {&near_hair, false, full}}),
            scene, 0.0f);
      check("a frame without glass", picture(scene, {{&hair, true, full}}), plain_hair, scene, 0.0f);
      check("a pane without a pixel", picture(scene, {{&killed_pane, true, full}, {&hair, true, full}}), plain_hair,
            scene, 0.0f);
      check("hair in another target",
            picture(other, {{&pane, true, full, false, &scene}, {&hair, true, full}}),
            picture(other, {{&hair, false, full}}), other, 0.0f);

      // A pane behind a wall leaves no trace, a pane in front of it does.
      check("the wall hides the pane", picture(scene, {{&pane, false, full, true}}), picture(scene, {}), scene, 0.0f);
      check("a hidden pane", picture(scene, {{&pane, true, full, true}, {&hair, true, full}}), plain_hair, scene, 0.0f);
      check("a pane in front of a wall", picture(scene, {{&front_pane, true, left, true}, {&hair, true, full}}),
            picture(scene, {{&hair, false, full}, {&front_pane, false, left, true}}), scene, rounding);

      // More panes than a pixel can hold: the first ones count, and the pixels beside stay clean.
      std::vector<Step> many(ShaderRecompiler::HairGlassLayout::Layers + 2, Step{&pane, true, left});
      many.push_back({&hair, true, full});
      const auto crowded = picture(scene, many);
      auto crowded_expected = plain_hair;
      const auto mapping = TextureGetRenderTargetFormat(Prospero::ChannelLayout::k32_32_32_32,
                                                        Prospero::ChannelType::kFloat, order).export_mapping;
      for (u32 i = 0; i < crowded_expected.size(); i++) {
        const auto channel = mapping.Map(i % 4);
        if (i / 4 % scene_edge >= 16 || channel == 3) continue;
        float under = background[i % 4], t = 1.0f, h = 0.0f;
        for (size_t drawn = 0; drawn + 1 < many.size(); drawn++) {
          under = pane.color[channel] + (*pane.through)[channel] * under;
          if (drawn < ShaderRecompiler::HairGlassLayout::Layers) {
            h = pane.color[channel] + (*pane.through)[channel] * h;
            t *= (*pane.through)[channel];
          }
        }
        crowded_expected[i] = std::bit_cast<u32>(under * (1.0f - hair.alpha) + t * hair.color[channel] + hair.alpha * h);
      }
      check("too many panes", crowded, crowded_expected, scene, rounding);

    }
    context.UnmapMemory(base, allocation_size);
    scheduler.Finish();
  }
  Require(name, "unmap", Libs::LibKernel::Memory::KernelMunmap(base, allocation_size) == 0,
          "direct mapping release failed");
  Require(name, "release",
          Libs::LibKernel::Memory::KernelReleaseDirectMemory(direct_offset, allocation_size) == 0,
          "direct-memory allocation release failed");
  std::printf("[gpu]     %-32s ok\n", name);
}

// The glass and hair shaders of the game, from the program store of an earlier session (a copy: opening
// it can shorten the file). Each takes part, gives valid SPIR-V, and the driver builds a pipeline from it.
void CheckHairGlassStore(const std::filesystem::path &path) {
  using ShaderRecompiler::HairGlassRole;
  constexpr const char *name = "HairGlassStore";
  EnsureRuntimeContext();
  ProgramStore store;
  const auto programs = store.Open(path);
  Require(name, "program store", !programs.empty(), "no programs in the file, or another layout");
  const auto vertex_module = CreateShaderModule(name, TestSpv::MakePassthroughVertexSpirv(false));
  std::map<uint64_t, u32> found;
  for (const auto &program : programs) {
    const auto role = ShaderRecompiler::HairGlassRoleOf(program.hash);
    if (program.stage != ShaderType::Pixel || role == HairGlassRole::None) {
      continue;
    }
    char hash[32] = {};
    std::snprintf(hash, sizeof(hash), "0x%016" PRIx64, program.hash);
    Require(name, hash, program.input_info.size() == sizeof(ShaderPixelInputInfo), "input info of another size");
    auto pixel = std::make_unique<ShaderPixelInputInfo>();
    std::memcpy(pixel.get(), program.input_info.data(), sizeof(ShaderPixelInputInfo));
    pixel->stage = {};
    ShaderRecompiler::CompileOptions options;
    options.stage = ShaderType::Pixel;
    options.shader_hash = program.hash;
    options.user_data = std::span(program.user_data).first(program.user_data_count);
    options.back_code = program.back_code;
    options.profile = &Maintenance8Profile;
    options.input_info.pixel = pixel.get();
    options.wave_size = pixel->wave_size;
    options.dump_ir = false;
    options.dump_label = name;
    const auto source = ShaderRecompiler::PrepareShaderSource(program.code, options);
    Require(name, hash, source.calls.empty(), "the shader calls functions");
    auto translated = ShaderRecompiler::TranslateProgram(source.decoded, options);
    Require(name, hash, !translated.build_failed, "the shader could not be translated");
    const auto result = ShaderRecompiler::CompileProgram(std::move(translated), options, program.specialization,
                                                         program.push_data_cursor);
    ValidateSpirv(hash, result.spirv);
    const auto &bindings = result.program.bindings;
    Require(name, hash, bindings.hair_glass_dword != ShaderRecompiler::IR::PushData::NoStart &&
                            bindings.hair_glass_role == role,
            "the shader does not take part");

    std::vector<vk::DescriptorSetLayoutBinding> layout_bindings;
    for (auto mask = bindings.descriptor_mask; mask != 0; mask &= mask - 1) {
      const auto index = std::countr_zero(mask);
      const auto kind = static_cast<ShaderRecompiler::IR::DescriptorBindingKind>(index);
      layout_bindings.push_back({ShaderRecompiler::IR::NativeBinding(ShaderType::Pixel, kind),
                                 NativeDescriptorType(kind), bindings.descriptor_counts[index],
                                 vk::ShaderStageFlagBits::eFragment});
    }
    vk::DescriptorSetLayoutCreateInfo set_info{};
    set_info.bindingCount = static_cast<uint32_t>(layout_bindings.size());
    set_info.pBindings = layout_bindings.data();
    vk::DescriptorSetLayout set_layout = nullptr;
    RequireVk(name, hash, m_device.createDescriptorSetLayout(&set_info, nullptr, &set_layout),
              "vkCreateDescriptorSetLayout");
    const vk::PushConstantRange push_range{vk::ShaderStageFlagBits::eFragment, 0,
                                           ShaderRecompiler::IR::NativePushConstantSize};
    vk::PipelineLayoutCreateInfo layout_info{};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push_range;
    vk::PipelineLayout layout = nullptr;
    RequireVk(name, hash, m_device.createPipelineLayout(&layout_info, nullptr, &layout), "vkCreatePipelineLayout");

    const auto pixel_module = CreateShaderModule(name, result.spirv);
    std::array<vk::PipelineShaderStageCreateInfo, 2> stages{};
    stages[0].stage = vk::ShaderStageFlagBits::eVertex;
    stages[0].module = vertex_module;
    stages[1].stage = vk::ShaderStageFlagBits::eFragment;
    stages[1].module = pixel_module;
    stages[0].pName = stages[1].pName = "main";
    const vk::VertexInputBindingDescription vertex_binding{0, 6 * sizeof(float), vk::VertexInputRate::eVertex};
    const std::array<vk::VertexInputAttributeDescription, 2> attributes{{
        {0, 0, vk::Format::eR32G32Sfloat, 0}, {1, 0, vk::Format::eR32G32B32A32Sfloat, 2 * sizeof(float)}}};
    vk::PipelineVertexInputStateCreateInfo vertex_input{};
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &vertex_binding;
    vertex_input.vertexAttributeDescriptionCount = static_cast<uint32_t>(attributes.size());
    vertex_input.pVertexAttributeDescriptions = attributes.data();
    vk::PipelineInputAssemblyStateCreateInfo input_assembly{};
    input_assembly.topology = vk::PrimitiveTopology::eTriangleList;
    const vk::Viewport viewport{0, 0, 1708, 960, 0, 1};
    const vk::Rect2D scissor{{0, 0}, {1708, 960}};
    vk::PipelineViewportStateCreateInfo viewport_state{};
    viewport_state.viewportCount = viewport_state.scissorCount = 1;
    viewport_state.pViewports = &viewport;
    viewport_state.pScissors = &scissor;
    vk::PipelineRasterizationStateCreateInfo raster{};
    raster.lineWidth = 1.0f;
    vk::PipelineMultisampleStateCreateInfo multisample{};
    vk::PipelineDepthStencilStateCreateInfo depth{};
    depth.depthTestEnable = true;
    depth.depthCompareOp = vk::CompareOp::eGreaterOrEqual;
    vk::PipelineColorBlendAttachmentState blend{};
    blend.blendEnable = true;
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = vk::BlendFactor::eOne;
    blend.dstColorBlendFactor = pixel->dual_source_blending ? vk::BlendFactor::eSrc1Color
                                                            : vk::BlendFactor::eOneMinusSrcAlpha;
    blend.dstAlphaBlendFactor = pixel->dual_source_blending ? vk::BlendFactor::eSrc1Alpha
                                                            : vk::BlendFactor::eOneMinusSrcAlpha;
    blend.colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                           vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
    vk::PipelineColorBlendStateCreateInfo color_blend{};
    color_blend.attachmentCount = 1;
    color_blend.pAttachments = &blend;
    const auto color_format = vk::Format::eB10G11R11UfloatPack32;
    vk::PipelineRenderingCreateInfo rendering{};
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &color_format;
    rendering.depthAttachmentFormat = rendering.stencilAttachmentFormat = vk::Format::eD32SfloatS8Uint;
    vk::GraphicsPipelineCreateInfo pipeline_info{};
    pipeline_info.pNext = &rendering;
    pipeline_info.stageCount = static_cast<uint32_t>(stages.size());
    pipeline_info.pStages = stages.data();
    pipeline_info.pVertexInputState = &vertex_input;
    pipeline_info.pInputAssemblyState = &input_assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &raster;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pDepthStencilState = &depth;
    pipeline_info.pColorBlendState = &color_blend;
    pipeline_info.layout = layout;
    vk::Pipeline pipeline = nullptr;
    const auto begin = std::chrono::steady_clock::now();
    RequireVk(name, hash, m_device.createGraphicsPipelines(nullptr, 1, &pipeline_info, nullptr, &pipeline),
              "vkCreateGraphicsPipelines");
    std::printf("[gpu]     %s role=%u words=%zu shader data=%u%s pipeline %.0f ms\n", hash, static_cast<u32>(role),
                result.spirv.size(), bindings.ShaderDataDwords(), bindings.UsesPushData() ? "" : " (buffer)",
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count());
    m_device.destroyPipeline(pipeline, nullptr);
    m_device.destroyShaderModule(pixel_module, nullptr);
    m_device.destroyPipelineLayout(layout, nullptr);
    m_device.destroyDescriptorSetLayout(set_layout, nullptr);
    found[program.hash]++;
  }
  m_device.destroyShaderModule(vertex_module, nullptr);
  Require(name, "shaders", !found.empty(), "no glass or hair shader in the file (is KYTY_HAIR_GLASS=1 set?)");
  std::printf("[gpu]     %-32s ok, %zu shaders\n", name, found.size());
}
