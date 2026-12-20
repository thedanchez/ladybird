/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "ExternalSurfaceProducerGPU.h"
#include <AK/Array.h>
#include <AK/ByteString.h>
#include <AK/Format.h>
#include <AK/ScopeGuard.h>
#include <AK/StringView.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <LibGfx/VulkanContext.h>
#include <LibGfx/VulkanImage.h>
#include <fcntl.h>
#include <gbm.h>
#include <libdrm/drm_fourcc.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#ifndef EGL_CONTEXT_PRIORITY_LEVEL_IMG
#    define EGL_CONTEXT_PRIORITY_LEVEL_IMG 0x3100
#    define EGL_CONTEXT_PRIORITY_LOW_IMG 0x3103
#endif

struct ExternalSurfaceProducerGPU::Impl {
    AK_ALLOC_WITH_KMALLOC;

    int fd { -1 };
    gbm_device* gbm { nullptr };
    EGLDisplay display { EGL_NO_DISPLAY };
    EGLContext context { EGL_NO_CONTEXT };
    GLuint program { 0 };
    GLint color_location { -1 };
    GLint iterations_location { -1 };
    Gfx::IntSize size;
    u32 format { 0 };
    Vector<u64> modifiers;
    bool mapped { false };
    Optional<Gfx::VulkanContext> vulkan;
    int shader_iterations { 0 };
    int strips { 1 };
    PFNEGLCREATEIMAGEKHRPROC create_image { nullptr };
    PFNEGLDESTROYIMAGEKHRPROC destroy_image { nullptr };
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture { nullptr };
    PFNEGLCREATESYNCKHRPROC create_sync { nullptr };
    PFNEGLDESTROYSYNCKHRPROC destroy_sync { nullptr };
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_native_fence { nullptr };

    ~Impl()
    {
        if (display != EGL_NO_DISPLAY) {
            if (program)
                glDeleteProgram(program);
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            if (context != EGL_NO_CONTEXT)
                eglDestroyContext(display, context);
            eglTerminate(display);
        }
        if (gbm)
            gbm_device_destroy(gbm);
        if (fd >= 0)
            close(fd);
    }
};

struct ExternalSurfaceProducerGPU::Buffer::Impl {
    AK_ALLOC_WITH_KMALLOC;

    explicit Impl(ExternalSurfaceProducerGPU::Impl& owner)
        : owner(owner)
    {
    }

    ExternalSurfaceProducerGPU::Impl& owner;
    gbm_bo* bo { nullptr };
    RefPtr<Gfx::VulkanImage> vulkan_image;
    EGLImageKHR image { EGL_NO_IMAGE_KHR };
    GLuint texture { 0 };
    GLuint framebuffer { 0 };

    ~Impl()
    {
        if (framebuffer)
            glDeleteFramebuffers(1, &framebuffer);
        if (texture)
            glDeleteTextures(1, &texture);
        if (image != EGL_NO_IMAGE_KHR)
            owner.destroy_image(owner.display, image);
        if (bo)
            gbm_bo_destroy(bo);
    }
};

ExternalSurfaceProducerGPU::ExternalSurfaceProducerGPU() = default;
ExternalSurfaceProducerGPU::~ExternalSurfaceProducerGPU() = default;
ExternalSurfaceProducerGPU::Buffer::~Buffer() = default;

Optional<u32> ExternalSurfaceProducerGPU::format_from_name(StringView name)
{
    if (name == "ARGB8888"sv)
        return DRM_FORMAT_ARGB8888;
    if (name == "XRGB8888"sv)
        return DRM_FORMAT_XRGB8888;
    if (name == "ABGR8888"sv)
        return DRM_FORMAT_ABGR8888;
    if (name == "XBGR8888"sv)
        return DRM_FORMAT_XBGR8888;
    if (name == "ARGB2101010"sv)
        return DRM_FORMAT_ARGB2101010;
    if (name == "XRGB2101010"sv)
        return DRM_FORMAT_XRGB2101010;
    if (name == "ABGR2101010"sv)
        return DRM_FORMAT_ABGR2101010;
    if (name == "XBGR2101010"sv)
        return DRM_FORMAT_XBGR2101010;
    return {};
}

bool ExternalSurfaceProducerGPU::format_has_alpha(u32 format)
{
    return format == DRM_FORMAT_ARGB8888 || format == DRM_FORMAT_ABGR8888 || format == DRM_FORMAT_ARGB2101010 || format == DRM_FORMAT_ABGR2101010;
}

static ErrorOr<int> open_render_node(Gfx::DrmRenderNode node)
{
    auto path = ByteString::formatted("/dev/dri/renderD{}", node.minor);
    int fd = open(path.characters(), O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return Error::from_errno(errno);
    struct stat status {};
    if (fstat(fd, &status) < 0 || status.st_rdev != makedev(node.major, node.minor)) {
        close(fd);
        return Error::from_string_literal("The Compositor's render node is not at its usual path");
    }
    return fd;
}

static ErrorOr<GLuint> compile_shader(GLenum type, char const* source)
{
    auto shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint compiled = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        char log[1024] {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        warnln("Shader compilation failed: {}", log);
        glDeleteShader(shader);
        return Error::from_string_literal("Shader compilation failed");
    }
    return shader;
}

ErrorOr<NonnullOwnPtr<ExternalSurfaceProducerGPU>> ExternalSurfaceProducerGPU::create(Gfx::DrmRenderNode node, Gfx::IntSize size, u32 format, ReadonlySpan<u64> modifiers, bool mapped, Allocator allocator, int shader_iterations, int strips, bool low_priority)
{
    auto producer = adopt_own(*new ExternalSurfaceProducerGPU);
    producer->m_impl = make<Impl>();
    auto& impl = *producer->m_impl;
    impl.size = size;
    impl.format = format;
    impl.mapped = mapped;
    impl.shader_iterations = shader_iterations;
    impl.strips = max(1, strips);
    if (mapped) {
        if (!modifiers.contains_slow(DRM_FORMAT_MOD_LINEAR))
            return Error::from_string_literal("The Compositor cannot import a linear buffer for the CPU to write");
        impl.modifiers.append(DRM_FORMAT_MOD_LINEAR);
    } else {
        impl.modifiers.append(modifiers.data(), modifiers.size());
    }
    if (impl.modifiers.is_empty())
        return Error::from_string_literal("The Compositor can import this format in no layout");

    impl.fd = TRY(open_render_node(node));
    impl.gbm = gbm_create_device(impl.fd);
    if (!impl.gbm)
        return Error::from_string_literal("GBM cannot open the Compositor's render node");
    if (mapped)
        return producer;
    if (allocator == Allocator::Vulkan) {
        impl.vulkan = TRY(Gfx::create_vulkan_context());
        if (!impl.vulkan->render_node.has_value() || *impl.vulkan->render_node != node)
            return Error::from_string_literal("Vulkan picked another GPU than the Compositor's");
    }

    impl.display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, impl.gbm, nullptr);
    if (impl.display == EGL_NO_DISPLAY || !eglInitialize(impl.display, nullptr, nullptr))
        return Error::from_string_literal("EGL cannot use the GBM device");
    auto extensions = StringView { eglQueryString(impl.display, EGL_EXTENSIONS), strlen(eglQueryString(impl.display, EGL_EXTENSIONS)) };
    for (auto required : { "EGL_KHR_surfaceless_context"sv, "EGL_EXT_image_dma_buf_import_modifiers"sv, "EGL_ANDROID_native_fence_sync"sv, "EGL_KHR_no_config_context"sv }) {
        if (!extensions.contains(required))
            return Error::from_string_literal("EGL lacks a required extension");
    }
    if (low_priority && !extensions.contains("EGL_IMG_context_priority"sv))
        return Error::from_string_literal("EGL cannot lower the context priority");
    if (!eglBindAPI(EGL_OPENGL_ES_API))
        return Error::from_string_literal("EGL cannot bind OpenGL ES");
    Vector<EGLint, 5> attributes { EGL_CONTEXT_MAJOR_VERSION, 3 };
    if (low_priority) {
        attributes.append(EGL_CONTEXT_PRIORITY_LEVEL_IMG);
        attributes.append(EGL_CONTEXT_PRIORITY_LOW_IMG);
    }
    attributes.append(EGL_NONE);
    impl.context = eglCreateContext(impl.display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attributes.data());
    if (impl.context == EGL_NO_CONTEXT || !eglMakeCurrent(impl.display, EGL_NO_SURFACE, EGL_NO_SURFACE, impl.context))
        return Error::from_string_literal("EGL cannot create a surfaceless OpenGL ES 3 context");

    impl.create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
    impl.destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
    impl.image_target_texture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    impl.create_sync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(eglGetProcAddress("eglCreateSyncKHR"));
    impl.destroy_sync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(eglGetProcAddress("eglDestroySyncKHR"));
    impl.dup_native_fence = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    if (!impl.create_image || !impl.destroy_image || !impl.image_target_texture || !impl.create_sync || !impl.destroy_sync || !impl.dup_native_fence)
        return Error::from_string_literal("EGL lacks an extension function");

    // The loop cannot be removed by the compiler, so each pixel costs roughly the same and an unsynchronized read
    // catches the image while only part of it holds the new color.
    auto vertex = TRY(compile_shader(GL_VERTEX_SHADER, R"(#version 300 es
void main()
{
    vec2 position = vec2(float((gl_VertexID & 1) << 2) - 1.0, float((gl_VertexID & 2) << 1) - 1.0);
    gl_Position = vec4(position, 0.0, 1.0);
}
)"));
    auto fragment = TRY(compile_shader(GL_FRAGMENT_SHADER, R"(#version 300 es
precision highp float;
uniform vec4 color;
uniform int iterations;
out vec4 output_color;
void main()
{
    float value = fract(gl_FragCoord.x * 0.013 + gl_FragCoord.y * 0.007);
    for (int i = 0; i < iterations; ++i)
        value = fract(sin(value * 12.9898 + float(i)) * 43758.5453);
    output_color = color + vec4(step(2.0, value));
}
)"));
    impl.program = glCreateProgram();
    glAttachShader(impl.program, vertex);
    glAttachShader(impl.program, fragment);
    glLinkProgram(impl.program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = 0;
    glGetProgramiv(impl.program, GL_LINK_STATUS, &linked);
    if (!linked)
        return Error::from_string_literal("Shader program linking failed");
    impl.color_location = glGetUniformLocation(impl.program, "color");
    impl.iterations_location = glGetUniformLocation(impl.program, "iterations");
    return producer;
}

ErrorOr<NonnullOwnPtr<ExternalSurfaceProducerGPU::Buffer>> ExternalSurfaceProducerGPU::allocate_buffer()
{
    auto& impl = *m_impl;
    auto buffer = make<Buffer>();
    buffer->impl = make<Buffer::Impl>(impl);
    auto& buffer_impl = *buffer->impl;
    auto& handle = buffer->handle;
    handle.size = impl.size;
    handle.drm_format = impl.format;
    if (impl.vulkan.has_value()) {
        auto vk_format = Gfx::drm_format_to_vk_format(impl.format);
        VERIFY(vk_format.has_value());
        buffer_impl.vulkan_image = TRY(Gfx::create_shared_vulkan_image(*impl.vulkan, impl.size.width(), impl.size.height(), *vk_format, impl.modifiers));
        int fd = buffer_impl.vulkan_image->get_dma_buf_fd();
        if (fd < 0)
            return Error::from_string_literal("Vulkan cannot export a dma-buf");
        handle.modifier = buffer_impl.vulkan_image->info.modifier;
        handle.objects.append(IPC::File::adopt_fd(fd));
        handle.planes.append({ .object_index = 0, .offset = 0, .pitch = static_cast<u32>(buffer_impl.vulkan_image->info.row_pitch) });
    } else {
        // Rendering is requested for both modes: the mapped buffer is still sampled by Vulkan through the same layout.
        buffer_impl.bo = gbm_bo_create_with_modifiers2(impl.gbm, impl.size.width(), impl.size.height(), impl.format, impl.modifiers.data(), impl.modifiers.size(), GBM_BO_USE_RENDERING);
        if (!buffer_impl.bo)
            return Error::from_string_literal("GBM cannot allocate a buffer in an importable layout");
        if (gbm_bo_get_plane_count(buffer_impl.bo) != 1)
            return Error::from_string_literal("GBM allocated a multi-plane buffer");
        int fd = gbm_bo_get_fd(buffer_impl.bo);
        if (fd < 0)
            return Error::from_string_literal("GBM cannot export a dma-buf");
        handle.modifier = gbm_bo_get_modifier(buffer_impl.bo);
        handle.objects.append(IPC::File::adopt_fd(fd));
        handle.planes.append({ .object_index = 0, .offset = gbm_bo_get_offset(buffer_impl.bo, 0), .pitch = gbm_bo_get_stride_for_plane(buffer_impl.bo, 0) });
    }
    if (impl.mapped)
        return buffer;

    auto const& plane = handle.planes.first();
    Array<EGLint, 17> attributes {
        EGL_WIDTH, impl.size.width(),
        EGL_HEIGHT, impl.size.height(),
        EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(impl.format),
        EGL_DMA_BUF_PLANE0_FD_EXT, handle.objects.first().fd(),
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, static_cast<EGLint>(plane.offset),
        EGL_DMA_BUF_PLANE0_PITCH_EXT, static_cast<EGLint>(plane.pitch),
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, static_cast<EGLint>(handle.modifier & 0xffffffff),
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, static_cast<EGLint>(handle.modifier >> 32),
        EGL_NONE
    };
    buffer_impl.image = impl.create_image(impl.display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
    if (buffer_impl.image == EGL_NO_IMAGE_KHR)
        return Error::from_string_literal("EGL cannot import the GBM buffer");
    glGenTextures(1, &buffer_impl.texture);
    glBindTexture(GL_TEXTURE_2D, buffer_impl.texture);
    impl.image_target_texture(GL_TEXTURE_2D, buffer_impl.image);
    glGenFramebuffers(1, &buffer_impl.framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, buffer_impl.framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buffer_impl.texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return Error::from_string_literal("OpenGL ES cannot render to the GBM buffer");
    return buffer;
}

void ExternalSurfaceProducerGPU::wait_for_gpu()
{
    glFinish();
}

static u32 to_10_bit(u8 value)
{
    return (static_cast<u32>(value) * 1023 + 127) / 255;
}

static u32 pixel_in_format(Gfx::Color color, u32 format)
{
    switch (format) {
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XRGB8888:
        return color.value();
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_XBGR8888:
        return (static_cast<u32>(color.alpha()) << 24) | (static_cast<u32>(color.blue()) << 16) | (static_cast<u32>(color.green()) << 8) | color.red();
    case DRM_FORMAT_ARGB2101010:
    case DRM_FORMAT_XRGB2101010:
        return (static_cast<u32>(color.alpha() >> 6) << 30) | (to_10_bit(color.red()) << 20) | (to_10_bit(color.green()) << 10) | to_10_bit(color.blue());
    case DRM_FORMAT_ABGR2101010:
    case DRM_FORMAT_XBGR2101010:
        return (static_cast<u32>(color.alpha() >> 6) << 30) | (to_10_bit(color.blue()) << 20) | (to_10_bit(color.green()) << 10) | to_10_bit(color.red());
    default:
        VERIFY_NOT_REACHED();
    }
}

ErrorOr<void> ExternalSurfaceProducerGPU::write_mapped_frame(Buffer& buffer, Gfx::Bitmap const& pixels)
{
    auto& impl = *m_impl;
    VERIFY(impl.mapped && pixels.size() == impl.size);
    u32 stride = 0;
    void* map_data = nullptr;
    auto* mapped = static_cast<u8*>(gbm_bo_map(buffer.impl->bo, 0, 0, impl.size.width(), impl.size.height(), GBM_BO_TRANSFER_WRITE, &stride, &map_data));
    if (!mapped)
        return Error::from_string_literal("GBM cannot map the linear buffer");
    for (int y = 0; y < impl.size.height(); ++y) {
        auto* row = reinterpret_cast<u32*>(mapped + static_cast<size_t>(y) * stride);
        auto const* source = pixels.scanline(y);
        for (int x = 0; x < impl.size.width(); ++x)
            row[x] = pixel_in_format(Gfx::Color::from_bgra(source[x]), impl.format);
    }
    // NB: Unmapping flushes any staging copy, which then becomes the buffer's implicit write fence.
    gbm_bo_unmap(buffer.impl->bo, map_data);
    return {};
}

ErrorOr<Optional<IPC::File>> ExternalSurfaceProducerGPU::draw_frame(Buffer& buffer, Gfx::Color color, bool explicit_fence)
{
    auto& impl = *m_impl;
    VERIFY(!impl.mapped);
    glBindFramebuffer(GL_FRAMEBUFFER, buffer.impl->framebuffer);
    glViewport(0, 0, impl.size.width(), impl.size.height());
    glUseProgram(impl.program);
    glUniform4f(impl.color_location, color.red() / 255.f, color.green() / 255.f, color.blue() / 255.f, 1.f);
    glUniform1i(impl.iterations_location, impl.shader_iterations);
    glEnable(GL_SCISSOR_TEST);
    // Each strip is its own submission, so the GPU scheduler can run a reader between two of them when nothing makes
    // the reader wait for the last one.
    for (int strip = 0; strip < impl.strips; ++strip) {
        int top = impl.size.height() * strip / impl.strips;
        int bottom = impl.size.height() * (strip + 1) / impl.strips;
        glScissor(0, top, impl.size.width(), bottom - top);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFlush();
    }
    glDisable(GL_SCISSOR_TEST);
    if (!explicit_fence) {
        // NB: No glFinish: the commit goes out while the GPU is still drawing. The flush above made the kernel attach
        //     the implicit write fences that the Compositor exports.
        return Optional<IPC::File> {};
    }
    Array<EGLint, 3> attributes { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, EGL_NO_NATIVE_FENCE_FD_ANDROID, EGL_NONE };
    auto sync = impl.create_sync(impl.display, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes.data());
    if (sync == EGL_NO_SYNC_KHR)
        return Error::from_string_literal("EGL cannot create a native fence");
    ScopeGuard destroy_sync = [&] { impl.destroy_sync(impl.display, sync); };
    glFlush();
    int fd = impl.dup_native_fence(impl.display, sync);
    if (fd == EGL_NO_NATIVE_FENCE_FD_ANDROID)
        return Error::from_string_literal("EGL cannot export the native fence");
    return Optional<IPC::File> { IPC::File::adopt_fd(fd) };
}
