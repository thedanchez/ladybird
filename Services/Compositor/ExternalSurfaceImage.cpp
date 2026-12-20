/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/AnyOf.h>
#include <Compositor/ExternalSurfaceImage.h>
#include <Compositor/SkiaBackendContext.h>
#include <LibCore/Environment.h>
#include <LibGfx/VulkanImage.h>
#include <core/SkImage.h>

#ifdef AK_OS_LINUX
#    include <linux/dma-buf.h>
#    include <poll.h>
#    include <sys/ioctl.h>
#endif

#ifdef USE_VULKAN_DMABUF_IMAGES
#    include <core/SkColorSpace.h>
#    include <gpu/MutableTextureState.h>
#    include <gpu/ganesh/GrBackendSurface.h>
#    include <gpu/ganesh/GrDirectContext.h>
#    include <gpu/ganesh/SkImageGanesh.h>
#    include <gpu/ganesh/vk/GrVkBackendSurface.h>
#    include <gpu/ganesh/vk/GrVkTypes.h>
#    include <gpu/vk/VulkanMutableTextureState.h>
#    include <string.h>
#endif

namespace Compositor {

#ifdef USE_VULKAN_DMABUF_IMAGES
// Skia wraps only textures that it can also copy from and to.
static constexpr VkImageUsageFlags image_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

// Each Skia image that borrows the Vulkan image holds a reference, which Skia drops once no GPU work samples it.
struct ImportedVulkanImage : public RefCounted<ImportedVulkanImage> {
    AK_ALLOC_WITH_KMALLOC;

    ImportedVulkanImage(NonnullRefPtr<Gfx::SkiaBackendContext> backend, Gfx::ImportedDmaBufImage imported, VkFormat format, Gfx::IntSize size, bool has_alpha)
        : backend(move(backend))
        , imported(imported)
        , format(format)
        , size(size)
        , has_alpha(has_alpha)
    {
    }

    ~ImportedVulkanImage()
    {
        auto device = backend->vulkan_context().logical_device;
        vkDestroyImage(device, imported.image, nullptr);
        vkFreeMemory(device, imported.memory, nullptr);
    }

    NonnullRefPtr<Gfx::SkiaBackendContext> backend;
    Gfx::ImportedDmaBufImage imported;
    VkFormat format;
    Gfx::IntSize size;
    bool has_alpha { false };
};
#endif

struct ExternalSurfaceImage::Impl {
    AK_ALLOC_WITH_KMALLOC;

#ifdef USE_VULKAN_DMABUF_IMAGES
    RefPtr<ImportedVulkanImage> vulkan_image;
#endif
    sk_sp<SkImage> image;
};

#ifdef USE_VULKAN_DMABUF_IMAGES

// The color type that Skia samples the format as, with the alpha channel forced to opaque when the buffer has none.
static Optional<SkColorType> color_type_for(VkFormat format, bool has_alpha)
{
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM:
        return has_alpha ? kBGRA_8888_SkColorType : kRGB_888x_SkColorType;
    case VK_FORMAT_R8G8B8A8_UNORM:
        return has_alpha ? kRGBA_8888_SkColorType : kRGB_888x_SkColorType;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        // NB: Skia's Ganesh has no BGR_101010x, and an opaque alpha type does not make it ignore the alpha bits, which
        //     an X format leaves undefined (Mesa zeroes them). So XRGB2101010 cannot be drawn.
        if (!has_alpha)
            return {};
        return kBGRA_1010102_SkColorType;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return has_alpha ? kRGBA_1010102_SkColorType : kRGB_101010x_SkColorType;
    default:
        return {};
    }
}

static GrBackendTexture backend_texture_of(SkImage const& image)
{
    GrBackendTexture texture;
    VERIFY(SkImages::GetBackendTextureFromImage(&image, &texture, false));
    return texture;
}

// EGL and the Compositor's Vulkan are different driver instances, so ownership crosses the foreign queue family, with
// the image staying in the general layout.
static skgpu::MutableTextureState const& foreign_state()
{
    static auto const state = skgpu::MutableTextureStates::MakeVulkan(VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_FOREIGN_EXT);
    return state;
}

// A new Skia image for each commit: Skia caches what it reads back from an image by the image's ID, which would keep a
// raster painting such as a screenshot showing an older commit. The new image starts out owned by the foreign queue
// family, so Skia acquires it before its first sample.
static sk_sp<SkImage> borrow_image(ImportedVulkanImage& vulkan_image)
{
    GrVkImageInfo info;
    info.fImage = vulkan_image.imported.image;
    info.fAlloc.fMemory = vulkan_image.imported.memory;
    info.fImageTiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
    info.fImageLayout = VK_IMAGE_LAYOUT_GENERAL;
    info.fFormat = vulkan_image.format;
    info.fImageUsageFlags = image_usage;
    info.fLevelCount = 1;
    info.fCurrentQueueFamily = VK_QUEUE_FAMILY_FOREIGN_EXT;
    info.fSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    auto texture = GrBackendTextures::MakeVk(vulkan_image.size.width(), vulkan_image.size.height(), info);
    // NB: Skia calls the release helper even when wrapping fails. Nothing is uploaded or copied.
    vulkan_image.ref();
    return SkImages::BorrowTextureFrom(vulkan_image.backend->sk_context(), texture, kTopLeft_GrSurfaceOrigin, *color_type_for(vulkan_image.format, vulkan_image.has_alpha), vulkan_image.has_alpha ? kPremul_SkAlphaType : kOpaque_SkAlphaType, SkColorSpace::MakeSRGB(), [](void* context) { static_cast<ImportedVulkanImage*>(context)->unref(); }, &vulkan_image);
}
#endif

Vector<u64> ExternalSurfaceImage::importable_modifiers([[maybe_unused]] Gfx::SkiaBackendContext& backend, [[maybe_unused]] u32 drm_format)
{
#ifdef USE_VULKAN_DMABUF_IMAGES
    // NB: Only a format whose name says it has alpha has alpha that the producer has to fill in.
    auto has_alpha = drm_format == DRM_FORMAT_ARGB8888 || drm_format == DRM_FORMAT_ABGR8888 || drm_format == DRM_FORMAT_ARGB2101010 || drm_format == DRM_FORMAT_ABGR2101010;
    auto format = Gfx::drm_format_to_vk_format(drm_format);
    if (format.has_value() && color_type_for(*format, has_alpha).has_value())
        return Gfx::importable_drm_format_modifiers(backend.vulkan_context(), *format, image_usage);
#endif
    return {};
}

ExternalSurfaceImage::ExternalSurfaceImage()
    : m_impl(make<Impl>())
{
}

ExternalSurfaceImage::~ExternalSurfaceImage() = default;

ErrorOr<NonnullRefPtr<ExternalSurfaceImage>> ExternalSurfaceImage::import([[maybe_unused]] RefPtr<Gfx::SkiaBackendContext> const& backend, [[maybe_unused]] Gfx::LinuxDmaBufHandle const& dmabuf, [[maybe_unused]] bool has_alpha)
{
#ifdef USE_VULKAN_DMABUF_IMAGES
    if (!backend)
        return Error::from_string_literal("dma-bufs need GPU painting");
    auto format = Gfx::drm_format_to_vk_format(dmabuf.drm_format);
    if (!format.has_value() || !color_type_for(*format, has_alpha).has_value())
        return Error::from_string_literal("Unsupported external surface DRM format");
    auto const& context = backend->vulkan_context();
    auto has_foreign_queue_family = any_of(context.enabled_device_extensions, [](char const* extension) {
        return strcmp(extension, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) == 0;
    });
    if (!has_foreign_queue_family)
        return Error::from_string_literal("dma-bufs from other drivers need VK_EXT_queue_family_foreign");

    auto imported = TRY(Gfx::import_linux_dmabuf_image(context.physical_device, context.logical_device, context.ext_procs.get_memory_fd_properties, dmabuf, *format, image_usage));
    auto vulkan_image = adopt_ref(*new ImportedVulkanImage(*backend, imported, *format, dmabuf.size, has_alpha));
    auto image = borrow_image(*vulkan_image);
    if (!image)
        return Error::from_string_literal("Skia cannot wrap the imported external surface");

    auto external_image = adopt_ref(*new ExternalSurfaceImage);
    external_image->m_impl->vulkan_image = move(vulkan_image);
    external_image->m_impl->image = move(image);
    return external_image;
#else
    return Error::from_string_literal("This build cannot import dma-bufs");
#endif
}

sk_sp<SkImage> ExternalSurfaceImage::sk_image() const
{
    return m_impl->image;
}

void ExternalSurfaceImage::will_show_new_frame()
{
#ifdef USE_VULKAN_DMABUF_IMAGES
    if (auto image = borrow_image(*m_impl->vulkan_image))
        m_impl->image = move(image);
    else
        warnln("Compositor: Could not wrap an external surface buffer for a new commit");
#endif
}

void ExternalSurfaceImage::release_to_producer()
{
#ifdef USE_VULKAN_DMABUF_IMAGES
    auto& context = *m_impl->vulkan_image->backend->sk_context();
    VERIFY(context.setBackendTextureState(backend_texture_of(*m_impl->image), foreign_state()));
    // NB: The frames that sampled the buffer have finished, and a release after sampling writes nothing, so the
    //     CPU does not wait for it.
    if (!context.submit(GrSyncCpu::kNo))
        warnln("Compositor: Could not release an external surface buffer to its producer");
#endif
}

ErrorOr<Optional<IPC::File>> external_surface_acquire_fence([[maybe_unused]] Optional<Gfx::LinuxDmaBufHandle> const& dmabuf, Optional<IPC::File> acquire_fence)
{
#ifdef AK_OS_LINUX
    // NB: This disables the explicit and the implicit wait, but not the ownership barriers.
    static bool const disable_wait = Core::Environment::get("LADYBIRD_EXTERNAL_SURFACE_DISABLE_ACQUIRE_WAIT"sv).value_or({}) == "1"sv;
    if (disable_wait)
        return Optional<IPC::File> {};
    if (acquire_fence.has_value() || !dmabuf.has_value())
        return acquire_fence;
    dma_buf_export_sync_file exported {};
    exported.flags = DMA_BUF_SYNC_READ;
    exported.fd = -1;
    if (ioctl(dmabuf->objects.first().fd(), DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exported) < 0)
        return Error::from_errno(errno);
    return Optional<IPC::File> { IPC::File::adopt_fd(exported.fd) };
#else
    return acquire_fence;
#endif
}

bool external_surface_fence_is_signaled([[maybe_unused]] int fd)
{
#ifdef AK_OS_LINUX
    pollfd descriptor { .fd = fd, .events = POLLIN, .revents = 0 };
    int result;
    do {
        result = poll(&descriptor, 1, 0);
    } while (result < 0 && errno == EINTR);
    // NB: A fence that signaled with an error, or that is no fence at all, does not hold the surface back forever.
    return result != 0;
#else
    return true;
#endif
}

}
