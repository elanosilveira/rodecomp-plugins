// Programs (RenderLayerApi.h): ReShade FX source compiled by ReShade's own compiler (reshadefx) for the device in use,
// as ReShade's runtime does: Direct3D bytecode (shader model 3 on Direct3D 9, 5 on 10 to 12), GLSL on OpenGL, SPIR-V
// on Vulkan. Its technique's passes become pipelines; its uniforms, samplers and textures are reflected from the
// compiled module, so an effect binds them by name and never sees a register.
// Layout of every program: parameter 0 the uniforms as push constants (Direct3D 9: float registers from c0;
// Direct3D 12: root constants at b0). Direct3D 9 binds texture and sampler together (one push-descriptor range of
// sampler_with_resource_view, s0 up); elsewhere the samplers are static in the layout (no descriptor per draw) and
// the textures are a push-descriptor range of shader resource views (t0 up).
// Vulkan differs: SPIR-V reads the uniforms from a uniform buffer (set 0, binding 0) and samples combined image
// samplers (set 1), and a layout has at most one push-descriptor set. The samplers are moved into set 0 after the
// buffer (bindings 1 up, PatchSpirv), and the layout is that one push-descriptor set: the buffer (written per bind
// from the backend's upload ring, pushUniforms) and the textures with their samplers static. Vertex strides are
// dynamic state (the backend binds them with each buffer), and so is the stencil reference of passes that use it.
// OpenGL binds like Direct3D 9: a sampler object per binding with its texture on that unit (sampler_with_resource_view,
// units 0 up), and the uniforms are push constants (ReShade's uniform buffer at binding 0, which the GLSL's _Globals
// block reads). Its GLSL is generated with the vertical flip ReShade's runtime uses (NDC y = -1 is the top row, as
// RendererOpenGL's textures are top-down), and every shader's entry point is main.
// A pass's pipeline depends on where it is bound (the target's format, a depth buffer and its test): each combination
// is created at its first use and kept with the program. The pass's stencil states apply whenever a depth buffer is.
#include "Layer.h"

#include <effect_parser.hpp>
#include <effect_preprocessor.hpp>

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

using namespace reshade::api;

namespace {
  sampler_desc Convert(const reshadefx::sampler_desc& s) {
    sampler_desc d = {};
    d.filter = static_cast<filter_mode>(s.filter);
    d.address_u = static_cast<texture_address_mode>(s.address_u);
    d.address_v = static_cast<texture_address_mode>(s.address_v);
    d.address_w = static_cast<texture_address_mode>(s.address_w);
    d.min_lod = s.min_lod;
    d.max_lod = s.max_lod;
    d.mip_lod_bias = s.lod_bias;
    return d;
  }

  blend_factor Convert(reshadefx::blend_factor f) {
    switch (f) {
      case reshadefx::blend_factor::zero: return blend_factor::zero;
      case reshadefx::blend_factor::source_color: return blend_factor::source_color;
      case reshadefx::blend_factor::one_minus_source_color: return blend_factor::one_minus_source_color;
      case reshadefx::blend_factor::dest_color: return blend_factor::dest_color;
      case reshadefx::blend_factor::one_minus_dest_color: return blend_factor::one_minus_dest_color;
      case reshadefx::blend_factor::source_alpha: return blend_factor::source_alpha;
      case reshadefx::blend_factor::one_minus_source_alpha: return blend_factor::one_minus_source_alpha;
      case reshadefx::blend_factor::dest_alpha: return blend_factor::dest_alpha;
      case reshadefx::blend_factor::one_minus_dest_alpha: return blend_factor::one_minus_dest_alpha;
      default: return blend_factor::one;
    }
  }

  blend_op Convert(reshadefx::blend_op o) {
    switch (o) {
      case reshadefx::blend_op::subtract: return blend_op::subtract;
      case reshadefx::blend_op::reverse_subtract: return blend_op::reverse_subtract;
      case reshadefx::blend_op::min: return blend_op::min;
      case reshadefx::blend_op::max: return blend_op::max;
      default: return blend_op::add;
    }
  }

  reshadefx::codegen* Codegen(device_api api) {
    switch (api) {
      case device_api::d3d9: return reshadefx::create_codegen_dxbc(30, false, false, 3);
      case device_api::d3d10:
      case device_api::d3d11:
      case device_api::d3d12: return reshadefx::create_codegen_dxbc(50, false, false, 3);
      case device_api::opengl: return reshadefx::create_codegen_glsl(false, false, false, false, true);
      case device_api::vulkan: return reshadefx::create_codegen_spirv(true, false, false);
      default: return nullptr;
    }
  }
  stencil_op Convert(reshadefx::stencil_op o) {
    switch (o) {
      case reshadefx::stencil_op::zero: return stencil_op::zero;
      case reshadefx::stencil_op::replace: return stencil_op::replace;
      case reshadefx::stencil_op::increment_saturate: return stencil_op::increment_saturate;
      case reshadefx::stencil_op::decrement_saturate: return stencil_op::decrement_saturate;
      case reshadefx::stencil_op::invert: return stencil_op::invert;
      case reshadefx::stencil_op::increment: return stencil_op::increment;
      case reshadefx::stencil_op::decrement: return stencil_op::decrement;
      default: return stencil_op::keep;
    }
  }

  // How a pass is bound: which depth test its pipeline has.
  enum class DepthMode { none, test, write };

  // Vulkan: the combined samplers reshadefx puts in descriptor set 1 move to set 0, after the uniform buffer.
  void PatchSpirv(std::string& code) {
    constexpr uint32_t kDecorate = 71, kBinding = 33, kDescriptorSet = 34;
    const size_t count = code.size() / 4;
    if (count < 5) return;
    std::vector<uint32_t> words(count);
    std::memcpy(words.data(), code.data(), count * 4);
    std::vector<uint32_t> moved;
    for (int pass = 0; pass < 2; ++pass) {
      for (size_t at = 5; at < count;) {
        const uint32_t length = words[at] >> 16;
        if (length == 0 || at + length > count) return;
        if ((words[at] & 0xFFFF) == kDecorate && length >= 4) {
          const uint32_t target = words[at + 1], decoration = words[at + 2];
          if (pass == 0 && decoration == kDescriptorSet && words[at + 3] == 1) {
            words[at + 3] = 0;
            moved.push_back(target);
          } else if (pass == 1 && decoration == kBinding && std::find(moved.begin(), moved.end(), target) != moved.end()) {
            ++words[at + 3];
          }
        }
        at += length;
      }
    }
    std::memcpy(code.data(), words.data(), count * 4);
  }
}

struct RenderLayerProgram {
  struct Binding {
    uint32_t slot;
    int texture;   // index among the effect's textures
    int sampler;   // Direct3D 9: index in `samplers`
  };
  // A pass's pipeline for one way of binding it, created at its first use.
  struct Variant {
    format target;
    format depth;
    DepthMode mode;
    pipeline pipe;
  };
  struct Pass {
    std::string vs, ps, vsEntry, psEntry;
    blend_desc blend = {};
    depth_stencil_desc stencil = {};  // the pass's stencil states; depth decided per variant
    primitive_topology topology = primitive_topology::triangle_list;
    bool srgb = false;
    std::vector<Variant> variants;
    std::vector<Binding> bindings;
    uint32_t slots = 0;  // highest slot + 1
  };
  device* device = nullptr;
  device_api api = device_api::d3d9;
  bool d3d9 = false;
  bool combined = false;  // Direct3D 9 or OpenGL: a sampler object per binding, bound with its texture
  pipeline_layout layout = {};
  std::vector<input_element> inputs;
  std::vector<std::string> semantics;  // what inputs[].semantic points at
  std::vector<Pass> passes;
  std::vector<std::string> textures;
  std::vector<std::pair<std::string, uint32_t>> uniforms;
  unsigned uniformSize = 0;
  std::vector<sampler> samplers;
};

namespace {
  // The pass's pipeline for this target, depth buffer and depth test; null when the device refuses it.
  pipeline Pipeline(RenderLayerProgram& program, RenderLayerProgram::Pass& pass, format target, format depth, DepthMode mode) {
    target = format_to_default_typed(target, pass.srgb);
    for (const auto& v : pass.variants)
      if (v.target == target && v.depth == depth && v.mode == mode) return v.pipe;
    shader_desc vsDesc = {pass.vs.data(), pass.vs.size()};
    shader_desc psDesc = {pass.ps.data(), pass.ps.size()};
    if (program.api == device_api::vulkan) {
      vsDesc.entry_point = pass.vsEntry.c_str();
      psDesc.entry_point = pass.psEntry.c_str();
    } else if (program.api == device_api::opengl) {
      // reshadefx's GLSL renames every entry point to main.
      vsDesc.entry_point = psDesc.entry_point = "main";
    }
    rasterizer_desc rasterizer = {};
    rasterizer.cull_mode = cull_mode::none;
    depth_stencil_desc depthState = pass.stencil;
    depthState.depth_enable = mode != DepthMode::none;
    depthState.depth_write_mask = mode == DepthMode::write;
    depthState.depth_func = mode == DepthMode::none ? compare_op::always : compare_op::less_equal;
    if (mode == DepthMode::none) depthState.stencil_enable = false;
    // Vulkan only (elsewhere these are dynamic anyway): the stride, and the stencil reference Bind sets.
    dynamic_state dynamics[] = {dynamic_state::input_element_stride, dynamic_state::front_stencil_reference_value};
    const uint32_t dynamicCount = program.api != device_api::vulkan ? 0u : depthState.stencil_enable ? 2u : 1u;
    const pipeline_subobject subobjects[] = {
      {pipeline_subobject_type::dynamic_pipeline_states, dynamicCount, dynamics},
      {pipeline_subobject_type::vertex_shader, 1, &vsDesc},
      {pipeline_subobject_type::pixel_shader, 1, &psDesc},
      {pipeline_subobject_type::input_layout, static_cast<uint32_t>(program.inputs.size()), program.inputs.data()},
      {pipeline_subobject_type::render_target_formats, 1, &target},
      {pipeline_subobject_type::depth_stencil_format, depth == format::unknown ? 0u : 1u, &depth},
      {pipeline_subobject_type::primitive_topology, 1, &pass.topology},
      {pipeline_subobject_type::blend_state, 1, &pass.blend},
      {pipeline_subobject_type::rasterizer_state, 1, &rasterizer},
      {pipeline_subobject_type::depth_stencil_state, 1, &depthState},
    };
    pipeline created = {};
    if (!program.device->create_pipeline(program.layout, static_cast<uint32_t>(std::size(subobjects)), subobjects, &created)) return {0};
    pass.variants.push_back({target, depth, mode, created});
    return created;
  }
}

std::unique_ptr<reshadefx::codegen> renderlayer::Generate(device_api api, const char* source, std::string& errors) {
  std::unique_ptr<reshadefx::codegen> codegen(Codegen(api));
  if (!codegen) {
    errors += "RenderLayer: no shader compiler for this device\n";
    return nullptr;
  }
  reshadefx::preprocessor preprocessor;
  // Direct3D 9 gives the pixel position without the half-pixel offset the others include.
  preprocessor.add_macro_definition("RENDERLAYER_PIXEL_OFFSET", api == device_api::d3d9 ? "0.5" : "0.0");
  // 1 where tex2DgatherR is one hardware gather (shader model 5); Direct3D 9 emulates it with four fetches.
  preprocessor.add_macro_definition("RENDERLAYER_GATHER", api == device_api::d3d12 ? "1" : "0");
  // 1 where RenderLayer_DrawInstances draws (per-instance inputs and SV_VertexID).
  preprocessor.add_macro_definition("RENDERLAYER_INSTANCING",
                                    api == device_api::d3d12 || api == device_api::vulkan || api == device_api::opengl ? "1" : "0");
  const bool preprocessed = preprocessor.append_string(source);
  errors += preprocessor.errors();
  reshadefx::parser parser;
  const bool parsed = preprocessed && parser.parse(preprocessor.output(), codegen.get());
  errors += parser.errors();
  if (!parsed) return nullptr;
  return codegen;
}

const reshadefx::technique* renderlayer::ChooseTechnique(const reshadefx::effect_module& module, const char* technique) {
  const reshadefx::technique* chosen = nullptr;
  for (const auto& candidate : module.techniques)
    if (technique ? candidate.name == technique : module.techniques.size() == 1) chosen = &candidate;
  return chosen;
}

RenderLayerProgram* RenderLayer_CreateProgram(device* device, format, const char* source, const input_element* inputs,
                                              unsigned inputCount, std::string& errors, const char* technique) {
  const device_api api = device->get_api();
  std::unique_ptr<reshadefx::codegen> codegen = renderlayer::Generate(api, source, errors);
  if (!codegen) return nullptr;
  auto program = std::make_unique<RenderLayerProgram>();
  program->device = device;
  program->api = api;
  program->d3d9 = api == device_api::d3d9;
  program->combined = program->d3d9 || api == device_api::opengl;
  program->inputs.assign(inputs, inputs + inputCount);
  program->semantics.reserve(inputCount);
  for (auto& input : program->inputs) {
    program->semantics.emplace_back(input.semantic ? input.semantic : "");
    input.semantic = program->semantics.back().c_str();
  }

  const reshadefx::effect_module& module = codegen->module();
  const reshadefx::technique* chosen = renderlayer::ChooseTechnique(module, technique);
  if (!chosen || chosen->passes.empty()) {
    errors += technique ? std::string("RenderLayer: no technique ") + technique + " with passes\n"
                        : std::string("RenderLayer: the source must have exactly one technique\n");
    return nullptr;
  }

  for (const auto& uniform : module.uniforms) program->uniforms.emplace_back(uniform.name, uniform.offset);
  program->uniformSize = (module.total_uniform_size + 15) & ~15u;
  std::vector<std::string> uniqueTextures;
  for (const auto& texture : module.textures) {
    if (!texture.semantic.empty()) continue;
    program->textures.push_back(texture.name);
    uniqueTextures.push_back(texture.unique_name);
  }
  const auto textureOf = [&](const reshadefx::sampler& s) {
    for (size_t i = 0; i < uniqueTextures.size(); ++i)
      if (uniqueTextures[i] == s.texture_name) return static_cast<int>(i);
    return -1;
  };

  // Bindings and states of every pass, and (outside Direct3D 9 and OpenGL) the sampler states they share.
  std::vector<sampler_desc> staticSamplers;
  uint32_t slots = 0;
  for (const auto& source : chosen->passes) {
    RenderLayerProgram::Pass pass;
    if (program->combined) {
      for (const auto& binding : source.sampler_bindings) {
        const reshadefx::sampler& info = module.samplers[binding.index];
        sampler created = {};
        if (!device->create_sampler(Convert(info), &created)) {
          errors += "RenderLayer: a sampler could not be created\n";
          RenderLayer_DestroyProgram(program.release());
          return nullptr;
        }
        program->samplers.push_back(created);
        pass.bindings.push_back({binding.entry_point_binding, textureOf(info), static_cast<int>(program->samplers.size() - 1)});
        pass.slots = std::max(pass.slots, binding.entry_point_binding + 1);
      }
    } else {
      for (const auto& binding : source.sampler_bindings) {
        if (staticSamplers.size() <= binding.entry_point_binding) staticSamplers.resize(binding.entry_point_binding + 1);
        staticSamplers[binding.entry_point_binding] = Convert(module.samplers[binding.index]);
      }
      for (const auto& binding : source.texture_bindings) {
        pass.bindings.push_back({binding.entry_point_binding, textureOf(module.samplers[binding.index]), -1});
        pass.slots = std::max(pass.slots, binding.entry_point_binding + 1);
      }
    }
    for (const auto& binding : pass.bindings) {
      if (binding.texture < 0) {
        errors += "RenderLayer: a sampler reads a texture with a semantic, which programs do not provide\n";
        RenderLayer_DestroyProgram(program.release());
        return nullptr;
      }
    }
    slots = std::max(slots, pass.slots);

    std::string assembly;
    if (!codegen->assemble_code_for_entry_point(source.vs_entry_point, pass.vs, assembly, errors) ||
        !codegen->assemble_code_for_entry_point(source.ps_entry_point, pass.ps, assembly, errors)) {
      RenderLayer_DestroyProgram(program.release());
      return nullptr;
    }
    if (api == device_api::vulkan) {
      PatchSpirv(pass.vs);
      PatchSpirv(pass.ps);
    }
    pass.vsEntry = source.vs_entry_point;
    pass.psEntry = source.ps_entry_point;
    pass.srgb = source.srgb_write_enable;
    pass.topology = static_cast<primitive_topology>(source.topology);
    for (int t = 0; t < 8; ++t) {
      pass.blend.blend_enable[t] = source.blend_enable[t];
      pass.blend.source_color_blend_factor[t] = Convert(source.source_color_blend_factor[t]);
      pass.blend.dest_color_blend_factor[t] = Convert(source.dest_color_blend_factor[t]);
      pass.blend.color_blend_op[t] = Convert(source.color_blend_op[t]);
      pass.blend.source_alpha_blend_factor[t] = Convert(source.source_alpha_blend_factor[t]);
      pass.blend.dest_alpha_blend_factor[t] = Convert(source.dest_alpha_blend_factor[t]);
      pass.blend.alpha_blend_op[t] = Convert(source.alpha_blend_op[t]);
      pass.blend.render_target_write_mask[t] = source.render_target_write_mask[t];
    }
    depth_stencil_desc& s = pass.stencil;
    s.stencil_enable = source.stencil_enable;
    s.front_stencil_read_mask = s.back_stencil_read_mask = source.stencil_read_mask;
    s.front_stencil_write_mask = s.back_stencil_write_mask = source.stencil_write_mask;
    s.front_stencil_reference_value = s.back_stencil_reference_value = source.stencil_reference_value;
    // reshadefx's comparison functions are in compare_op's order.
    s.front_stencil_func = s.back_stencil_func = static_cast<compare_op>(source.stencil_comparison_func);
    s.front_stencil_pass_op = s.back_stencil_pass_op = Convert(source.stencil_pass_op);
    s.front_stencil_fail_op = s.back_stencil_fail_op = Convert(source.stencil_fail_op);
    s.front_stencil_depth_fail_op = s.back_stencil_depth_fail_op = Convert(source.stencil_depth_fail_op);
    program->passes.push_back(std::move(pass));
  }

  constant_range constants = {};
  constants.count = std::max(program->uniformSize / 4, 1u);
  constants.visibility = shader_stage::vertex | shader_stage::pixel;
  if (program->combined) {
    descriptor_range textures = {};
    textures.count = std::max(slots, 1u);
    textures.type = descriptor_type::sampler_with_resource_view;
    textures.visibility = shader_stage::vertex | shader_stage::pixel;
    const pipeline_layout_param params[] = {constants, textures};
    if (!device->create_pipeline_layout(2, params, &program->layout)) {
      errors += "RenderLayer: the pipeline layout could not be created\n";
      RenderLayer_DestroyProgram(program.release());
      return nullptr;
    }
  } else if (api == device_api::vulkan) {
    staticSamplers.resize(slots);
    descriptor_range_with_flags ranges[2] = {};
    ranges[0].binding = 0;
    ranges[0].count = 1;
    ranges[0].type = descriptor_type::constant_buffer;
    ranges[0].visibility = shader_stage::vertex | shader_stage::pixel;
    ranges[1].binding = 1;
    ranges[1].count = slots;
    ranges[1].type = descriptor_type::sampler_with_resource_view;
    ranges[1].visibility = shader_stage::vertex | shader_stage::pixel;
    ranges[1].static_samplers = staticSamplers.data();
    pipeline_layout_param param;
    param.type = pipeline_layout_param_type::push_descriptors_with_ranges_and_flags;
    param.descriptor_table_with_flags.count = slots ? 2u : 1u;
    param.descriptor_table_with_flags.ranges = ranges;
    if (!device->create_pipeline_layout(1, &param, &program->layout)) {
      errors += "RenderLayer: the pipeline layout could not be created\n";
      RenderLayer_DestroyProgram(program.release());
      return nullptr;
    }
  } else {
    descriptor_range_with_flags samplerRange = {};
    samplerRange.count = static_cast<uint32_t>(staticSamplers.size());
    samplerRange.type = descriptor_type::sampler;
    samplerRange.visibility = shader_stage::vertex | shader_stage::pixel;
    samplerRange.static_samplers = staticSamplers.data();
    descriptor_range textures = {};
    textures.count = std::max(slots, 1u);
    textures.type = descriptor_type::texture_shader_resource_view;
    textures.visibility = shader_stage::vertex | shader_stage::pixel;
    const pipeline_layout_param params[] = {constants, pipeline_layout_param(1, &samplerRange), textures};
    if (!device->create_pipeline_layout(3, params, &program->layout)) {
      errors += "RenderLayer: the pipeline layout could not be created\n";
      RenderLayer_DestroyProgram(program.release());
      return nullptr;
    }
  }
  return program.release();
}

void RenderLayer_DestroyProgram(RenderLayerProgram* program) {
  if (!program) return;
  for (const auto& pass : program->passes)
    for (const auto& variant : pass.variants) program->device->destroy_pipeline(variant.pipe);
  for (const sampler s : program->samplers) program->device->destroy_sampler(s);
  if (program->layout != 0) program->device->destroy_pipeline_layout(program->layout);
  delete program;
}

unsigned RenderLayer_UniformSize(const RenderLayerProgram* program) {
  return program->uniformSize;
}

int RenderLayer_Uniform(const RenderLayerProgram* program, const char* name) {
  for (const auto& uniform : program->uniforms)
    if (uniform.first == name) return static_cast<int>(uniform.second);
  return -1;
}

int RenderLayer_Texture(const RenderLayerProgram* program, const char* name) {
  for (size_t i = 0; i < program->textures.size(); ++i)
    if (program->textures[i] == name) return static_cast<int>(i);
  return -1;
}

namespace {
  // Binds `pass` drawing into `target` (width x height) with `depth` (format `depthFormat`) and that depth test.
  bool Bind(const RenderLayerProgram* constProgram, const RenderLayerFrame& frame, unsigned passIndex, resource_view target, format targetFormat,
            unsigned width, unsigned height, resource_view depth, format depthFormat, DepthMode mode, const void* uniforms,
            const resource_view* textures) {
    auto* program = const_cast<RenderLayerProgram*>(constProgram);
    RenderLayerProgram::Pass& pass = program->passes[passIndex];
    const pipeline pipe = Pipeline(*program, pass, targetFormat, depth == 0 ? format::unknown : depthFormat, mode);
    if (pipe == 0) return false;
    command_list* list = frame.list;
    if (frame.backend->bindTargets) frame.backend->bindTargets(frame, target, depth);
    else list->bind_render_targets_and_depth_stencil(1, &target, depth);
    list->bind_pipeline(pipeline_stage::all_graphics, pipe);
    if (frame.backend->boundPipeline) frame.backend->boundPipeline(frame);
    if (pass.stencil.stencil_enable && mode != DepthMode::none && !program->d3d9) {
      // The reference is dynamic outside Direct3D 9 (whose pipeline sets it); Vulkan and OpenGL set each face's.
      const dynamic_state states[] = {dynamic_state::front_stencil_reference_value, dynamic_state::back_stencil_reference_value};
      const uint32_t values[] = {pass.stencil.front_stencil_reference_value, pass.stencil.back_stencil_reference_value};
      list->bind_pipeline_states(program->api == device_api::d3d12 ? 1u : 2u, states, values);
    }
    const viewport view = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    list->bind_viewports(0, 1, &view);
    const rect scissor = {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
    list->bind_scissor_rects(0, 1, &scissor);
    if (program->uniformSize) {
      if (frame.backend->pushUniforms) frame.backend->pushUniforms(frame, program->layout, uniforms, program->uniformSize);
      else list->push_constants(shader_stage::vertex | shader_stage::pixel, program->layout, 0, 0, program->uniformSize / 4, uniforms);
    }
    if (program->d3d9) {
      // ReShade's shader model 3 code moves SV_Position by half a pixel with this (effect_codegen_hlsl.cpp).
      const float texel[4] = {-1.0f / width, 1.0f / height, 0.0f, 0.0f};
      list->push_constants(shader_stage::vertex, program->layout, 0, 255 * 4, 4, texel);
    }
    RenderLayer_BindTextures(program, frame, passIndex, textures);
    return true;
  }

  void Readable(const RenderLayerFrame& frame, RenderLayerTarget& target, bool readable) {
    // Vulkan: what follows (this barrier, or the caller's own commands on the texture) cannot be in a render pass.
    if (frame.backend->flush) frame.backend->flush(frame);
    if (target.readable == readable) return;
    const resource_usage from = readable ? resource_usage::render_target : resource_usage::shader_resource;
    const resource_usage to = readable ? resource_usage::shader_resource : resource_usage::render_target;
    frame.list->barrier(1, &target.texture, &from, &to);
    target.readable = readable;
  }
}

void RenderLayer_BindPass(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass, const void* uniforms,
                          const resource_view* textures) {
  Bind(program, frame, pass, frame.target, frame.format, frame.width, frame.height, {0}, format::unknown, DepthMode::none, uniforms, textures);
}

bool RenderLayer_BindPassDepth(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass, const void* uniforms,
                               const resource_view* textures) {
  format depthFormat = format::unknown;
  const resource_view depth = frame.backend->worldDepth(frame, depthFormat);
  return depth != 0 &&
         Bind(program, frame, pass, frame.target, frame.format, frame.width, frame.height, depth, depthFormat, DepthMode::test, uniforms, textures);
}

bool RenderLayer_BindPassDepthWrite(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass, const void* uniforms,
                                    const resource_view* textures) {
  format depthFormat = format::unknown;
  const resource_view depth = frame.backend->worldDepth(frame, depthFormat);
  return depth != 0 &&
         Bind(program, frame, pass, frame.target, frame.format, frame.width, frame.height, depth, depthFormat, DepthMode::write, uniforms, textures);
}

void RenderLayer_BindPassTo(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass, RenderLayerTarget* target,
                            const void* uniforms, const resource_view* textures) {
  Readable(frame, *target, false);
  Bind(program, frame, pass, target->rtv, target->format, target->width, target->height, target->dsv, target->depthFormat,
       target->dsv != 0 ? DepthMode::write : DepthMode::none, uniforms, textures);
}

void RenderLayer_BindTextures(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass, const resource_view* textures) {
  const RenderLayerProgram::Pass& p = program->passes[pass];
  if (!p.slots) {
    if (!program->combined) frame.backend->bindViews(program->layout, nullptr, 0);
    return;
  }
  if (program->api == device_api::opengl) {
    // Every unit up to p.slots is bound: an unset one samples the backend's null view (an empty unit is incomplete).
    sampler_with_resource_view views[16] = {};
    for (uint32_t slot = 0; slot < p.slots; ++slot) views[slot].view = frame.backend->nullTexture;
    for (const auto& b : p.bindings)
      views[b.slot] = {program->samplers[b.sampler], textures[b.texture] != 0 ? textures[b.texture] : frame.backend->nullTexture};
    frame.list->push_descriptors(shader_stage::vertex | shader_stage::pixel, program->layout, 1,
                                 descriptor_table_update{{}, 0, 0, p.slots, descriptor_type::sampler_with_resource_view, views});
  } else if (program->d3d9) {
    sampler_with_resource_view views[16] = {};
    for (const auto& b : p.bindings) views[b.slot] = {program->samplers[b.sampler], textures[b.texture]};
    frame.list->push_descriptors(shader_stage::pixel, program->layout, 1,
                                 descriptor_table_update{{}, 0, 0, p.slots, descriptor_type::sampler_with_resource_view, views});
    // Shader model 3 vertex shaders read D3DVERTEXTEXTURESAMPLER0..3: the first four slots, the same textures.
    frame.list->push_descriptors(shader_stage::vertex, program->layout, 1,
                                 descriptor_table_update{{}, 0, 0, std::min(p.slots, 4u), descriptor_type::sampler_with_resource_view, views});
  } else {
    resource_view views[16] = {};
    // Every slot up to p.slots is copied: an unset or unbound one gets the backend's null view.
    for (uint32_t slot = 0; slot < p.slots; ++slot) views[slot] = frame.backend->nullTexture;
    for (const auto& b : p.bindings)
      if (textures[b.texture] != 0) views[b.slot] = textures[b.texture];
    frame.backend->bindViews(program->layout, views, p.slots);
  }
}

bool RenderLayer_Draw(const RenderLayerFrame& frame, const void* vertices, unsigned vertexCount, unsigned stride) {
  renderlayer::NoteGpuWork();
  return frame.backend->draw(frame, vertices, vertexCount, stride);
}

RenderLayerTarget* RenderLayer_CreateTarget(device* device, unsigned width, unsigned height, format format, bool depth) {
  auto target = std::make_unique<RenderLayerTarget>();
  target->width = width;
  target->height = height;
  target->format = format;
  const resource_desc desc(width, height, 1, 1, format, 1, memory_heap::default_,
                           resource_usage::render_target | resource_usage::shader_resource | resource_usage::copy_source | resource_usage::copy_dest);
  const bool farClear = depth && device->get_api() == device_api::d3d12;
  const bool created = farClear ? renderlayer::CreateFarTargetDX12(device, desc, resource_usage::shader_resource, &target->texture)
                                : device->create_resource(desc, nullptr, resource_usage::shader_resource, &target->texture);
  if (!created ||
      !device->create_resource_view(target->texture, resource_usage::render_target, resource_view_desc(format), &target->rtv) ||
      !device->create_resource_view(target->texture, resource_usage::shader_resource, resource_view_desc(format), &target->srv)) {
    RenderLayer_DestroyTarget(device, target.release());
    return nullptr;
  }
  if (depth) {
    // A depth buffer no shader reads: the format every device has.
    target->depthFormat = device->get_api() == device_api::d3d9 ? format::d24_unorm_x8_uint : format::d32_float;
    const resource_desc depthDesc(width, height, 1, 1, target->depthFormat, 1, memory_heap::default_, resource_usage::depth_stencil);
    // Direct3D 9 makes a depth buffer that is not a texture a surface.
    const resource_desc surfaceDesc(resource_type::surface, width, height, 1, 1, target->depthFormat, 1, memory_heap::default_,
                                    resource_usage::depth_stencil);
    const bool depthCreated = farClear ? renderlayer::CreateFarTargetDX12(device, depthDesc, resource_usage::depth_stencil_write, &target->depth)
                                       : device->create_resource(device->get_api() == device_api::d3d9 ? surfaceDesc : depthDesc,
                                                                 nullptr, resource_usage::depth_stencil_write, &target->depth);
    if (!depthCreated ||
        !device->create_resource_view(target->depth, resource_usage::depth_stencil, resource_view_desc(target->depthFormat), &target->dsv)) {
      RenderLayer_DestroyTarget(device, target.release());
      return nullptr;
    }
  }
  return target.release();
}

void RenderLayer_DestroyTarget(device* device, RenderLayerTarget* target) {
  if (!target) return;
  if (target->dsv != 0) device->destroy_resource_view(target->dsv);
  if (target->depth != 0) device->destroy_resource(target->depth);
  if (target->srv != 0) device->destroy_resource_view(target->srv);
  if (target->rtv != 0) device->destroy_resource_view(target->rtv);
  if (target->texture != 0) device->destroy_resource(target->texture);
  delete target;
}

void RenderLayer_ClearTarget(const RenderLayerFrame& frame, RenderLayerTarget* target, const float color[4], float depth) {
  renderlayer::NoteGpuWork();
  Readable(frame, *target, false);
  frame.backend->clear(frame, *target, color, depth);
}

resource_view RenderLayer_TargetTexture(const RenderLayerFrame& frame, RenderLayerTarget* target) {
  Readable(frame, *target, true);
  return target->srv;
}

void RenderLayer_MarkGpu(const RenderLayerFrame& frame, const char* point) {
  using MarkGpu = void (*)(const char*);
  static const MarkGpu mark = [] {
    const HMODULE module = GetModuleHandleA("RendererDX12.dll");
    return module ? reinterpret_cast<MarkGpu>(GetProcAddress(module, "RendererDX12_MarkGpu")) : nullptr;
  }();
  if (mark && frame.device->get_api() == reshade::api::device_api::d3d12 && renderlayer::TakeGpuWork()) mark(point);
}

void RenderLayer_CopyTargetTo(const RenderLayerFrame& frame, RenderLayerTarget* source, RenderLayerTarget* destination) {
  // Depth too when both have a depth buffer alike; not on Direct3D 9, whose depth surfaces cannot be copied.
  const bool depth = source->depth != 0 && destination->depth != 0 && source->depthFormat == destination->depthFormat &&
                     source->width == destination->width && source->height == destination->height &&
                     frame.device->get_api() != device_api::d3d9;
  renderlayer::NoteGpuWork();
  if (frame.backend->flush) frame.backend->flush(frame);
  const resource resources[] = {source->texture, destination->texture, source->depth, destination->depth};
  const resource_usage before[] = {source->readable ? resource_usage::shader_resource : resource_usage::render_target,
                                   destination->readable ? resource_usage::shader_resource : resource_usage::render_target,
                                   resource_usage::depth_stencil_write, resource_usage::depth_stencil_write};
  const resource_usage during[] = {resource_usage::copy_source, resource_usage::copy_dest, resource_usage::copy_source, resource_usage::copy_dest};
  const uint32_t count = depth ? 4 : 2;
  frame.list->barrier(count, resources, before, during);
  frame.list->copy_texture_region(source->texture, 0, nullptr, destination->texture, 0, nullptr);
  if (depth) frame.list->copy_texture_region(source->depth, 0, nullptr, destination->depth, 0, nullptr);
  frame.list->barrier(count, resources, during, before);
}

resource_view RenderLayer_GameTexture(const RenderLayerFrame& frame, const void* texture) {
  return texture ? frame.backend->gameTexture(frame, texture) : resource_view{0};
}

RenderLayerBuffer* RenderLayer_CreateBuffer(device*) {
  return new RenderLayerBuffer();
}

void RenderLayer_DestroyBuffer(device* device, RenderLayerBuffer* buffer) {
  if (!buffer) return;
  if (buffer->buffer != 0) device->destroy_resource(buffer->buffer);
  delete buffer;
}

bool RenderLayer_UploadBuffer(const RenderLayerFrame& frame, RenderLayerBuffer* buffer, const void* data, size_t bytes) {
  renderlayer::NoteGpuWork();
  return frame.backend->upload(frame, *buffer, data, bytes);
}

namespace {
  void DrawKept(const RenderLayerFrame& frame, const RenderLayerBuffer* buffer, unsigned stride, unsigned first, unsigned count,
                unsigned instances) {
    if (buffer->buffer == 0 || count == 0 || instances == 0) return;
    if (frame.backend->viewsFailed && *frame.backend->viewsFailed) return;
    renderlayer::NoteGpuWork();
    renderlayer::ForgetVertexBinding();
    if (frame.backend->drawBuffer) {
      frame.backend->drawBuffer(frame, buffer->buffer, stride, first, count, instances);
      return;
    }
    const uint64_t offset = 0;
    frame.list->bind_vertex_buffers(0, 1, &buffer->buffer, &offset, &stride);
    frame.list->draw(count, instances, first, 0);
  }
}

void RenderLayer_DrawBuffer(const RenderLayerFrame& frame, const RenderLayerBuffer* buffer, unsigned stride, unsigned firstVertex,
                            unsigned vertexCount) {
  DrawKept(frame, buffer, stride, firstVertex, vertexCount, 1);
}

void RenderLayer_DrawInstances(const RenderLayerFrame& frame, const RenderLayerBuffer* buffer, unsigned stride,
                               unsigned verticesPerInstance, unsigned instances) {
  // Direct3D 9 has neither SV_VertexID nor instancing through reshade::api's draw.
  if (frame.device->get_api() == device_api::d3d9) return;
  DrawKept(frame, buffer, stride, 0, verticesPerInstance, instances);
}
