// Programs (RenderLayerApi.h): ReShade FX source compiled by ReShade's own compiler (reshadefx) for the device in use,
// as ReShade's runtime does: Direct3D bytecode (shader model 3 on Direct3D 9, 5 on 10 to 12), GLSL on OpenGL, SPIR-V
// on Vulkan. Its technique's passes become pipelines; its uniforms, samplers and textures are reflected from the
// compiled module, so an effect binds them by name and never sees a register.
// Layout of every program: parameter 0 the uniforms as push constants (Direct3D 9: float registers from c0;
// Direct3D 12: root constants at b0). Direct3D 9 binds texture and sampler together (one push-descriptor range of
// sampler_with_resource_view, s0 up); elsewhere the samplers are static in the layout (no descriptor per draw) and
// the textures are a push-descriptor range of shader resource views (t0 up).
#include "Layer.h"

#include <effect_codegen.hpp>
#include <effect_parser.hpp>
#include <effect_preprocessor.hpp>

#include <memory>
#include <vector>

using namespace reshade::api;

struct RenderLayerProgram {
  struct Binding {
    uint32_t slot;
    int texture;   // index among the effect's textures
    int sampler;   // Direct3D 9: index in `samplers`
  };
  struct Pass {
    pipeline pipe = {};
    std::vector<Binding> bindings;
    uint32_t slots = 0;  // highest slot + 1
  };
  device* device = nullptr;
  bool d3d9 = false;
  pipeline_layout layout = {};
  std::vector<Pass> passes;
  std::vector<std::string> textures;
  std::vector<std::pair<std::string, uint32_t>> uniforms;
  unsigned uniformSize = 0;
  std::vector<sampler> samplers;
};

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
      case device_api::opengl: return reshadefx::create_codegen_glsl(false, false, false);
      case device_api::vulkan: return reshadefx::create_codegen_spirv(true, false, false);
      default: return nullptr;
    }
  }
}

RenderLayerProgram* RenderLayer_CreateProgram(device* device, format targetFormat, const char* source, const input_element* inputs,
                                              unsigned inputCount, std::string& errors) {
  const device_api api = device->get_api();
  std::unique_ptr<reshadefx::codegen> codegen(Codegen(api));
  if (!codegen) {
    errors += "RenderLayer: no shader compiler for this device\n";
    return nullptr;
  }
  auto program = std::make_unique<RenderLayerProgram>();
  program->device = device;
  program->d3d9 = api == device_api::d3d9;

  reshadefx::preprocessor preprocessor;
  // Direct3D 9 gives the pixel position without the half-pixel offset the others include.
  preprocessor.add_macro_definition("RENDERLAYER_PIXEL_OFFSET", program->d3d9 ? "0.5" : "0.0");
  const bool preprocessed = preprocessor.append_string(source);
  errors += preprocessor.errors();
  reshadefx::parser parser;
  const bool parsed = preprocessed && parser.parse(preprocessor.output(), codegen.get());
  errors += parser.errors();
  if (!parsed) return nullptr;

  const reshadefx::effect_module& module = codegen->module();
  if (module.techniques.size() != 1 || module.techniques[0].passes.empty()) {
    errors += "RenderLayer: the source must have exactly one technique\n";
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

  // Bindings of every pass, and (outside Direct3D 9) the sampler states they share.
  std::vector<sampler_desc> staticSamplers;
  uint32_t slots = 0;
  for (const auto& source : module.techniques[0].passes) {
    RenderLayerProgram::Pass pass;
    if (program->d3d9) {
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
    program->passes.push_back(std::move(pass));
  }

  constant_range constants = {};
  constants.count = std::max(program->uniformSize / 4, 1u);
  constants.visibility = shader_stage::vertex | shader_stage::pixel;
  if (program->d3d9) {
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

  for (size_t i = 0; i < program->passes.size(); ++i) {
    const reshadefx::pass& source = module.techniques[0].passes[i];
    std::string vs, ps, assembly;
    if (!codegen->assemble_code_for_entry_point(source.vs_entry_point, vs, assembly, errors) ||
        !codegen->assemble_code_for_entry_point(source.ps_entry_point, ps, assembly, errors)) {
      RenderLayer_DestroyProgram(program.release());
      return nullptr;
    }
    shader_desc vsDesc = {vs.data(), vs.size()};
    shader_desc psDesc = {ps.data(), ps.size()};
    if (api == device_api::vulkan || api == device_api::opengl) {
      vsDesc.entry_point = source.vs_entry_point.c_str();
      psDesc.entry_point = source.ps_entry_point.c_str();
    }
    const format target = format_to_default_typed(targetFormat, source.srgb_write_enable);
    const auto topology = static_cast<primitive_topology>(source.topology);
    blend_desc blend = {};
    for (int t = 0; t < 8; ++t) {
      blend.blend_enable[t] = source.blend_enable[t];
      blend.source_color_blend_factor[t] = Convert(source.source_color_blend_factor[t]);
      blend.dest_color_blend_factor[t] = Convert(source.dest_color_blend_factor[t]);
      blend.color_blend_op[t] = Convert(source.color_blend_op[t]);
      blend.source_alpha_blend_factor[t] = Convert(source.source_alpha_blend_factor[t]);
      blend.dest_alpha_blend_factor[t] = Convert(source.dest_alpha_blend_factor[t]);
      blend.alpha_blend_op[t] = Convert(source.alpha_blend_op[t]);
      blend.render_target_write_mask[t] = source.render_target_write_mask[t];
    }
    rasterizer_desc rasterizer = {};
    rasterizer.cull_mode = cull_mode::none;
    depth_stencil_desc depth = {};
    depth.depth_enable = false;
    depth.depth_write_mask = false;
    depth.depth_func = compare_op::always;
    const pipeline_subobject subobjects[] = {
      {pipeline_subobject_type::vertex_shader, 1, &vsDesc},
      {pipeline_subobject_type::pixel_shader, 1, &psDesc},
      {pipeline_subobject_type::input_layout, inputCount, const_cast<input_element*>(inputs)},
      {pipeline_subobject_type::render_target_formats, 1, const_cast<format*>(&target)},
      {pipeline_subobject_type::primitive_topology, 1, const_cast<primitive_topology*>(&topology)},
      {pipeline_subobject_type::blend_state, 1, &blend},
      {pipeline_subobject_type::rasterizer_state, 1, &rasterizer},
      {pipeline_subobject_type::depth_stencil_state, 1, &depth},
    };
    if (!device->create_pipeline(program->layout, static_cast<uint32_t>(std::size(subobjects)), subobjects, &program->passes[i].pipe)) {
      errors += "RenderLayer: the device refused pass " + std::to_string(i) + "'s pipeline\n";
      RenderLayer_DestroyProgram(program.release());
      return nullptr;
    }
  }
  return program.release();
}

void RenderLayer_DestroyProgram(RenderLayerProgram* program) {
  if (!program) return;
  for (const auto& pass : program->passes)
    if (pass.pipe != 0) program->device->destroy_pipeline(pass.pipe);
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

void RenderLayer_BindPass(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass, const void* uniforms,
                          const resource_view* textures) {
  command_list* list = frame.list;
  list->bind_render_targets_and_depth_stencil(1, &frame.target);
  list->bind_pipeline(pipeline_stage::all_graphics, program->passes[pass].pipe);
  const viewport view = {0.0f, 0.0f, static_cast<float>(frame.width), static_cast<float>(frame.height), 0.0f, 1.0f};
  list->bind_viewports(0, 1, &view);
  const rect scissor = {0, 0, static_cast<int32_t>(frame.width), static_cast<int32_t>(frame.height)};
  list->bind_scissor_rects(0, 1, &scissor);
  if (program->uniformSize)
    list->push_constants(shader_stage::vertex | shader_stage::pixel, program->layout, 0, 0, program->uniformSize / 4, uniforms);
  if (program->d3d9) {
    // ReShade's shader model 3 code moves SV_Position by half a pixel with this (effect_codegen_hlsl.cpp).
    const float texel[4] = {-1.0f / frame.width, 1.0f / frame.height, 0.0f, 0.0f};
    list->push_constants(shader_stage::vertex, program->layout, 0, 255 * 4, 4, texel);
  }
  RenderLayer_BindTextures(program, frame, pass, textures);
}

void RenderLayer_BindTextures(const RenderLayerProgram* program, const RenderLayerFrame& frame, unsigned pass, const resource_view* textures) {
  const RenderLayerProgram::Pass& p = program->passes[pass];
  if (!p.slots) return;
  if (program->d3d9) {
    sampler_with_resource_view views[16] = {};
    for (const auto& b : p.bindings) views[b.slot] = {program->samplers[b.sampler], textures[b.texture]};
    frame.list->push_descriptors(shader_stage::pixel, program->layout, 1,
                                 descriptor_table_update{{}, 0, 0, p.slots, descriptor_type::sampler_with_resource_view, views});
  } else {
    resource_view views[16] = {};
    for (const auto& b : p.bindings) views[b.slot] = textures[b.texture];
    frame.list->push_descriptors(shader_stage::vertex | shader_stage::pixel, program->layout, 2,
                                 descriptor_table_update{{}, 0, 0, p.slots, descriptor_type::texture_shader_resource_view, views});
  }
}

bool RenderLayer_Draw(const RenderLayerFrame& frame, const void* vertices, unsigned vertexCount, unsigned stride) {
  return frame.backend->draw(frame, vertices, vertexCount, stride);
}
