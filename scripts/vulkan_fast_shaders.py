"""Generate RendererVulkan's FastDraw shaders from the shared native shaders.

    python scripts/vulkan_fast_shaders.py [--glslang path/to/glslang.exe]

The sprite vertex shader calls the native vertex main for colors, coordinates and screen-space
transforms; the sprite fragment shader is the native one with texture0 read from a descriptor
array. Use glslang 16.7.0 (build/glslang-16.7.0/bin/glslang.exe; see scripts/native_shaders.py).
"""

import argparse
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

GRAPHICS = Path(__file__).resolve().parent.parent / "Plugins" / "Graphics"
PREFIX = "#version 450\n#define RO_VULKAN 1\n"
SPRITE_TEXTURE_SLOTS = 16384  # VulkanDevice's bindless array size, emitted as SpriteTextureSlots

INPUTS = re.compile(r"layout\(location = \d\) in (\w+) (\w+);")


def replace_once(source: str, old: str, new: str) -> str:
    if source.count(old) != 1:
        raise SystemExit(f"native shader no longer contains exactly one {old!r}")
    return source.replace(old, new)


def native_vertex_as_function(source: str) -> str:
    """The native vertex shader with its inputs as globals and main renamed NativeMain."""
    source, count = INPUTS.subn(r"\1 \2;", source)
    if count != 5:
        raise SystemExit("native vertex shader inputs changed")
    return replace_once(source, "void main() {", "void NativeMain() {")


def sprite_vertex(native: str) -> str:
    return native_vertex_as_function(native) + """
// SpriteQuad's pretransformed vertices in strip order and the texture's bindless slot.
struct SpriteVertex { vec4 position; uint diffuse, specular; vec2 uv; };
struct Sprite { SpriteVertex vertices[4]; uvec4 texture; };
layout(set = 1, binding = 0, std430) readonly buffer Sprites { Sprite sprites[]; };
layout(location = 4) flat out uint textureIndex;

void main() {
  SpriteVertex v = sprites[gl_InstanceIndex].vertices[gl_VertexIndex];
  position = v.position;
  diffuseBGRA = unpackUnorm4x8(v.diffuse);
  specularBGRA = unpackUnorm4x8(v.specular);
  texcoord0 = v.uv;
  texcoord1 = v.uv;
  textureIndex = sprites[gl_InstanceIndex].texture.x;
  NativeMain();
}
"""


def sprite_fragment(native: str) -> str:
    source = replace_once(native, "layout(binding = 0) uniform sampler2D texture0;", f"""\
// VulkanDevice's samplers in its order: {{point, linear}} x {{wrap, clamp, border}}.
layout(set = 2, binding = 0) uniform sampler samplers[6];
layout(set = 2, binding = 1) uniform texture2D textures[{SPRITE_TEXTURE_SLOTS}];
layout(location = 4) flat in uint textureIndex;
uint SamplerIndex(uint mode) {{
  uint m = mode & 0xFFu;
  return (m == 3u ? 1u : m == 4u ? 2u : 0u) + ((mode & 0x100u) != 0u ? 3u : 0u);
}}""")
    return replace_once(source, "texture(texture0, ",
                        "texture(sampler2D(textures[nonuniformEXT(textureIndex)], samplers[SamplerIndex(address.x)]), ")


def compile_shaders(compiler: str, folder: Path) -> str:
    header = (GRAPHICS / "RendererOpenGL" / "NativeShaders.h").read_text(encoding="utf-8")
    sources = dict(re.findall(r'Native(\w+)Shader\s*=\s*R"glsl\((.*?)\)glsl";', header, re.DOTALL))
    shaders = {
        "SpriteVertex": ("vert", PREFIX + sprite_vertex(sources["Vertex"])),
        "SpriteFragment": ("frag", PREFIX + "#extension GL_EXT_nonuniform_qualifier : require\n" + sprite_fragment(sources["Fragment"])),
    }
    lines = ["// Generated from RendererOpenGL/NativeShaders.h by scripts/vulkan_fast_shaders.py. Do not edit.",
             "#pragma once", "#include <cstdint>", "",
             f"inline constexpr std::uint32_t SpriteTextureSlots = {SPRITE_TEXTURE_SLOTS};"]
    for name, (stage, text) in shaders.items():
        source = folder / f"{name}.{stage}"
        source.write_text(text, encoding="utf-8", newline="\n")
        output = folder / f"{name}.spv"
        subprocess.run([compiler, "--target-env", "vulkan1.0", "-g0", "--spirv-val", "-o", str(output), str(source)], check=True)
        data = output.read_bytes()
        words = struct.unpack(f"<{len(data) // 4}I", data)
        lines.extend(["", f"inline constexpr std::uint32_t Fast{name}SPIRV[] = {{"])
        for i in range(0, len(words), 8):
            lines.append("  " + ", ".join(f"0x{word:08x}" for word in words[i:i + 8]) + ",")
        lines.append("};")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    default = Path(__file__).resolve().parent.parent / "build" / "glslang-16.7.0" / "bin" / "glslang.exe"
    parser.add_argument("--glslang", default=str(default) if default.exists() else "glslang")
    args = parser.parse_args()
    compiler = shutil.which(args.glslang)
    if not compiler or subprocess.check_output([compiler, "-dumpversion"], text=True).strip() != "11:16.7.0":
        parser.error("pass --glslang pointing to glslang 16.7.0 for reproducible SPIR-V")
    with tempfile.TemporaryDirectory() as folder:
        header = compile_shaders(str(Path(compiler).resolve()), Path(folder))
    (GRAPHICS / "RendererVulkan" / "FastShadersSPIRV.h").write_text(header, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
