glad 2.0.8's loaders for ReShade's Vulkan and OpenGL layers (ThirdParty/reshade/source/vulkan, opengl), generated with ReShade's own
options (ThirdParty/reshade/deps/glad.vcxproj: its API and extension lists, multi-context) and the current Khronos spec:

    python -m glad --out-path <dir> --api gl:compatibility=4.6,wgl=1.0,vulkan=1.4 --extensions <glad.vcxproj lists> c --mx

Kept: Vulkan (include/glad/vulkan.h, include/vk_platform.h, src/vulkan.c) for LayerVulkan, OpenGL and WGL
(include/glad/gl.h, include/glad/wgl.h, src/gl.c, src/wgl.c) for LayerOpenGL, and include/KHR/khrplatform.h.
