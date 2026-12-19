"""TorchFire's flame flipbook, step 1: a torch flame simulated and rendered with Blender (Mantaflow fire, Cycles).

  blender --background --factory-startup --python torch_flame.py -- <out dir>

Writes <out dir>/frame_####.png: the flame lit on black, one per simulation frame. bake_flipbook.py then packs them.
Our own work, released under CC0 1.0 (public domain), as is everything it produces.
"""
import sys
from pathlib import Path

import bpy

OUT = Path(sys.argv[sys.argv.index("--") + 1]).resolve()
FIRST, LAST = 1, 200  # simulated; the flipbook takes the settled end
WIDTH, HEIGHT = 256, 512  # rendered at twice the flipbook's frame, for clean edges

bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.frame_start, scene.frame_end = FIRST, LAST
scene.render.fps = 30

# The domain: a column over the torch head, the fire rising through it.
bpy.ops.mesh.primitive_cube_add(size=1, location=(0, 0, 1.15))
domain = bpy.context.object
domain.scale = (0.7, 0.7, 1.5)
bpy.ops.object.transform_apply(scale=True)
mod = domain.modifiers.new("Fluid", "FLUID")
mod.fluid_type = "DOMAIN"
s = mod.domain_settings
s.domain_type = "GAS"
s.resolution_max = 160
s.use_adaptive_domain = False
s.cache_directory = str(OUT / "cache")
s.cache_type = "ALL"
s.cache_frame_start, s.cache_frame_end = FIRST, LAST
s.time_scale = 1.0
s.vorticity = 0.35            # curls: the tongues fold
s.alpha = 0.6                 # smoke buoyancy
s.beta = 2.6                  # heat buoyancy: fast rise
s.burning_rate = 1.25         # fuel burns out quickly: tongues thin and detach
s.flame_smoke = 0.25
s.flame_vorticity = 0.9
s.flame_ignition = 1.2
s.flame_max_temp = 3.0
s.use_noise = True            # finer turbulence on top of the coarse sim
s.noise_scale = 2
s.noise_strength = 0.7
s.openvdb_cache_compress_type = "BLOSC"

# The emitter: a small cup of fuel, flickering in strength.
bpy.ops.mesh.primitive_cylinder_add(radius=0.11, depth=0.06, location=(0, 0, 0.5))
cup = bpy.context.object
flow = cup.modifiers.new("Fluid", "FLUID")
flow.fluid_type = "FLOW"
f = flow.flow_settings
f.flow_type = "FIRE"
f.flow_behavior = "INFLOW"
f.flow_source = "MESH"
f.surface_distance = 0.6
f.fuel_amount = 1.0
f.temperature = 1.6
f.use_initial_velocity = True
f.velocity_normal = 0.0
f.velocity_coord = (0.0, 0.0, 0.6)
# A turbulent texture on the emission: the fuel leaves in uneven gusts.
tex = bpy.data.textures.new("Gust", "CLOUDS")
tex.noise_scale = 0.08
f.use_texture = True
f.noise_texture = tex
f.texture_map_type = "AUTO"
f.texture_size = 1.0
for frame in range(FIRST, LAST + 1, 4):
    f.texture_offset = (frame * 0.11) % 1.0
    f.keyframe_insert("texture_offset", frame=frame)
cup.hide_render = True

# The flame's look: emission from the burning (flame field) through a black-body ramp; a thin smoke.
mat = bpy.data.materials.new("Fire")
mat.use_nodes = True
nodes, links = mat.node_tree.nodes, mat.node_tree.links
nodes.clear()
out = nodes.new("ShaderNodeOutputMaterial")
vol = nodes.new("ShaderNodeVolumePrincipled")
vol.inputs["Density"].default_value = 0.6
vol.inputs["Color"].default_value = (0.05, 0.05, 0.05, 1)
vol.inputs["Blackbody Intensity"].default_value = 0.0
flame = nodes.new("ShaderNodeAttribute")
flame.attribute_name = "flame"
ramp = nodes.new("ShaderNodeValToRGB")
el = ramp.color_ramp.elements
el[0].position, el[0].color = 0.12, (0, 0, 0, 1)  # thin burning: none, so the edge is sharp
el[1].position, el[1].color = 1.0, (1.0, 0.97, 0.85, 1)
for p, c in ((0.18, (0.35, 0.03, 0.0, 1)), (0.25, (1.0, 0.28, 0.02, 1)), (0.5, (1.0, 0.62, 0.15, 1)), (0.75, (1.0, 0.86, 0.5, 1))):
    e = el.new(p)
    e.color = c
strength = nodes.new("ShaderNodeMath")
strength.operation = "MULTIPLY"
strength.inputs[1].default_value = 60.0
links.new(flame.outputs["Fac"], ramp.inputs["Fac"])
links.new(ramp.outputs["Color"], vol.inputs["Emission Color"])
links.new(flame.outputs["Fac"], strength.inputs[0])
links.new(strength.outputs[0], vol.inputs["Emission Strength"])
links.new(vol.outputs[0], out.inputs["Volume"])
domain.data.materials.append(mat)

# An orthographic camera looking across at the flame, black world.
cam_data = bpy.data.cameras.new("Cam")
cam_data.type = "ORTHO"
cam_data.ortho_scale = 1.5
cam = bpy.data.objects.new("Cam", cam_data)
scene.collection.objects.link(cam)
cam.location = (0, -5, 1.2)
cam.rotation_euler = (1.5707963, 0, 0)
scene.camera = cam
world = bpy.data.worlds.new("Black")
world.use_nodes = True
world.node_tree.nodes["Background"].inputs[0].default_value = (0, 0, 0, 1)
scene.world = world

r = scene.render
r.engine = "CYCLES"
scene.cycles.samples = 128
scene.cycles.use_denoising = True
scene.cycles.volume_step_rate = 0.5
scene.cycles.device = "GPU"
prefs = bpy.context.preferences.addons["cycles"].preferences
prefs.compute_device_type = "OPTIX"
prefs.get_devices()
for d in prefs.devices:
    d.use = True
r.resolution_x, r.resolution_y = WIDTH, HEIGHT
r.resolution_percentage = 100
r.image_settings.file_format = "PNG"
r.image_settings.color_mode = "RGB"
r.image_settings.color_depth = "8"
scene.view_settings.view_transform = "Standard"
r.filepath = str(OUT / "frame_####")

bpy.context.view_layer.objects.active = domain
bpy.ops.fluid.bake_all()
bpy.ops.render.render(animation=True)
