#include "vk_renderer_internal.hpp"

#if WC_ENABLE_VULKAN

namespace wc {

#ifdef __ANDROID__
bool VkRenderer::Impl::export_ahb_dmabuf(uint64_t min_bytes,
                                         UniqueFd& out_fd,
                                         uint64_t& out_actual_bytes) noexcept {
    if (desired_width == 0U || desired_height == 0U) {
        return false;
    }
    size_t chosen = SIZE_MAX;
    uint64_t oldest = UINT64_MAX;
    {
        std::lock_guard<std::mutex> pool_lock(pool_mtx);
        for (size_t i = 0; i < ahb_pool.size(); ++i) {
            if (!ahb_pool[i].occupied) {
                chosen = i;
                break;
            }
            if (ahb_pool[i].wl_refs == 0U && ahb_pool[i].sf_refs == 0U &&
                ahb_pool[i].last_used < oldest) {
                oldest = ahb_pool[i].last_used;
                chosen = i;
            }
        }
    }
    if (chosen == SIZE_MAX) {
        return false;
    }

    constexpr uint64_t kFullLinearUsage =
        AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
        AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
        AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
    constexpr uint64_t kScanoutLinearUsage =
        AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
        AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

    AHardwareBuffer_Desc req_desc{};
    req_desc.width = desired_width;
    req_desc.height = desired_height;
    req_desc.layers = 1U;
    if (hdr_enabled) {
        req_desc.format = AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
        req_desc.usage = kFullLinearUsage;
    } else {
        const uint32_t want_fmt = (preferred_sdr_ahb_fmt != 0U)
                                      ? preferred_sdr_ahb_fmt
                                      : kAhbFormatBgra8888;
        req_desc.format = want_fmt;
        req_desc.usage = kFullLinearUsage;
        if (!AHardwareBuffer_isSupported(&req_desc)) {
            req_desc.usage = kScanoutLinearUsage;
        }
        if (!AHardwareBuffer_isSupported(&req_desc)) {
            req_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            req_desc.usage = kFullLinearUsage;
        }
    }

    auto alloc_and_extract = [](const AHardwareBuffer_Desc& desc,
                                AHardwareBuffer*& out_ahb,
                                AHardwareBuffer_Desc& out_desc,
                                UniqueFd& out_dmabuf_fd,
                                struct stat& out_st) noexcept -> bool {
        out_ahb = nullptr;
        out_dmabuf_fd.reset();
        if (AHardwareBuffer_allocate(&desc, &out_ahb) != 0 || out_ahb == nullptr) {
            return false;
        }
        AHardwareBuffer_describe(out_ahb, &out_desc);
        if (out_desc.stride == 0U) {
            AHardwareBuffer_release(out_ahb);
            out_ahb = nullptr;
            return false;
        }
        const native_handle* nh = AHardwareBuffer_getNativeHandle(out_ahb);
        if (nh == nullptr || nh->numFds < 1) {
            AHardwareBuffer_release(out_ahb);
            out_ahb = nullptr;
            return false;
        }
        const auto* nh_fds = reinterpret_cast<const int*>(nh + 1);
        if (nh_fds[0] < 0) {
            AHardwareBuffer_release(out_ahb);
            out_ahb = nullptr;
            return false;
        }
        UniqueFd dup_fd(::fcntl(nh_fds[0], F_DUPFD_CLOEXEC, 0));
        if (!dup_fd.valid() || ::fstat(dup_fd.get(), &out_st) != 0 || out_st.st_size <= 0) {
            AHardwareBuffer_release(out_ahb);
            out_ahb = nullptr;
            return false;
        }
        out_dmabuf_fd = std::move(dup_fd);
        return true;
    };

    AHardwareBuffer* ahb = nullptr;
    AHardwareBuffer_Desc got_desc{};
    UniqueFd dup_fd{};
    struct stat st{};
    if (!alloc_and_extract(req_desc, ahb, got_desc, dup_fd, st)) {
        return false;
    }

    uint64_t dmabuf_bytes = static_cast<uint64_t>(st.st_size);
    if (dmabuf_bytes < min_bytes) {
        const uint64_t stride_b = static_cast<uint64_t>(got_desc.stride) * 4ULL;
        const uint64_t needed_rows = (min_bytes + stride_b - 1ULL) / stride_b;
        AHardwareBuffer_release(ahb);
        ahb = nullptr;
        dup_fd.reset();
        if (needed_rows <= static_cast<uint64_t>(desired_height) || needed_rows > 16384ULL) {
            return false;
        }
        req_desc.height = static_cast<uint32_t>(needed_rows);
        if (!alloc_and_extract(req_desc, ahb, got_desc, dup_fd, st)) {
            return false;
        }
        dmabuf_bytes = static_cast<uint64_t>(st.st_size);
    }

    vk_log("export_ahb_dmabuf: logical=%ux%u alloc_h=%u fmt=0x%x stride_px=%u (%u B) dmabuf_bytes=%llu req=%llu",
           desired_width, desired_height, got_desc.height, got_desc.format,
           got_desc.stride, got_desc.stride * 4U,
           static_cast<unsigned long long>(dmabuf_bytes),
           static_cast<unsigned long long>(min_bytes));
    if (dmabuf_bytes < min_bytes) {
        AHardwareBuffer_release(ahb);
        return false;
    }

    std::lock_guard<std::mutex> pool_lock(pool_mtx);
    if (ahb_pool[chosen].occupied &&
        (ahb_pool[chosen].wl_refs != 0U || ahb_pool[chosen].sf_refs != 0U)) {
        AHardwareBuffer_release(ahb);
        return false;
    }
    if (ahb_pool[chosen].occupied) {
        destroy_ahb_slot(ahb_pool[chosen]);
    }

    auto& slot = ahb_pool[chosen];
    slot.occupied = true;
    slot.had_wl_binding = false;
    slot.st_dev = st.st_dev;
    slot.st_ino = st.st_ino;
    slot.size = dmabuf_bytes;
    slot.last_used = ++use_counter;
    slot.width = desired_width;
    slot.height = desired_height;
    slot.alloc_height = got_desc.height;
    slot.stride_px = got_desc.stride;
    slot.stride_bytes = got_desc.stride * 4U;
    slot.ahb_format = got_desc.format;
    slot.wl_refs = 0U;
    slot.sf_refs = 0U;
    slot.ahb = ahb;

    __android_log_print(
        ANDROID_LOG_INFO, "wayland_core",
        "exported Linear AHB pool[%zu] %ux%u fmt=0x%x stride_px=%u (%u B) size=%llu (req=%llu)",
        chosen, slot.width, slot.height, slot.ahb_format,
        slot.stride_px, slot.stride_bytes,
        static_cast<unsigned long long>(dmabuf_bytes),
        static_cast<unsigned long long>(min_bytes));

    out_actual_bytes = dmabuf_bytes;
    out_fd = std::move(dup_fd);
    return true;
}
#endif  // __ANDROID__

bool VkRenderer::Impl::is_pool_slot_referenced(size_t pool_idx) const noexcept {
    for (const auto& entry : cache) {
        if (entry.occupied && entry.kind == CacheEntryKind::kPoolBuffer &&
            entry.pool_index == pool_idx) {
            return true;
        }
    }
    return false;
}

void VkRenderer::Impl::destroy_export_slot(ExportedBufferSlot& slot) noexcept {
    if (!slot.occupied) {
        return;
    }
    if (slot.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, slot.buffer, nullptr);
        slot.buffer = VK_NULL_HANDLE;
    }
    if (slot.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, slot.memory, nullptr);
        slot.memory = VK_NULL_HANDLE;
    }
    slot.occupied = false;
    slot.st_dev = 0;
    slot.st_ino = 0;
    slot.last_used = 0;
    slot.size = 0;
}

void VkRenderer::Impl::destroy_cache_entry(VkImageCacheEntry& entry,
                                           bool release_unreferenced_pool) noexcept {
    if (!entry.occupied) {
        return;
    }
    const CacheEntryKind prev_kind = entry.kind;
    const size_t prev_pool_idx = entry.pool_index;

    if (entry.mmap_ptr != nullptr && entry.mmap_size > 0u) {
        (void)::munmap(entry.mmap_ptr, entry.mmap_size);
    }
    entry.mmap_ptr = nullptr;
    entry.mmap_size = 0;

    if (entry.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, entry.buffer, nullptr);
        entry.buffer = VK_NULL_HANDLE;
    }
    if (entry.buffer_memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, entry.buffer_memory, nullptr);
        entry.buffer_memory = VK_NULL_HANDLE;
    }
    if (entry.image != VK_NULL_HANDLE) {
        vkDestroyImage(device, entry.image, nullptr);
        entry.image = VK_NULL_HANDLE;
    }
    if (entry.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device, entry.memory, nullptr);
        entry.memory = VK_NULL_HANDLE;
    }
    entry.occupied = false;
    entry.uid = 0;
    entry.kind = CacheEntryKind::kNone;
    entry.pool_index = 0;
    entry.image_layout_initialized = false;

    if (release_unreferenced_pool && prev_kind == CacheEntryKind::kPoolBuffer &&
        prev_pool_idx < export_pool.size() && !is_pool_slot_referenced(prev_pool_idx)) {
        std::lock_guard<std::mutex> pool_lock(pool_mtx);
        destroy_export_slot(export_pool[prev_pool_idx]);
    }
}

VkImageCacheEntry* VkRenderer::Impl::alloc_victim_entry() noexcept {
    VkImageCacheEntry* victim = &cache[0];
    for (auto& entry : cache) {
        if (!entry.occupied) {
            return &entry;
        }
        if (entry.last_used < victim->last_used) {
            victim = &entry;
        }
    }
    wait_in_flight_fences();
    destroy_cache_entry(*victim, true);
    return victim;
}

VkImageCacheEntry* VkRenderer::Impl::get_or_import_entry(const DmabufDesc& buf) noexcept {
    for (auto& entry : cache) {
        if (entry.occupied && entry.uid == buf.uid) {
            std::lock_guard<std::mutex> pool_lock(pool_mtx);
            entry.last_used = ++use_counter;
            if (entry.kind == CacheEntryKind::kPoolBuffer &&
                entry.pool_index < export_pool.size()) {
                export_pool[entry.pool_index].last_used = entry.last_used;
            }
            return &entry;
        }
    }
    if (buf.num_planes == 0u || !buf.planes[0].fd.valid() || device == VK_NULL_HANDLE ||
        buf.width == 0u || buf.height == 0u || buf.planes[0].stride < buf.width * 4u) {
        return nullptr;
    }

    const VkFormat src_fmt = drm_to_vk_format(buf.format);
    if (src_fmt == VK_FORMAT_UNDEFINED) {
        return nullptr;
    }
    const VkDeviceSize required_span =
        static_cast<VkDeviceSize>(buf.planes[0].offset) +
        static_cast<VkDeviceSize>(buf.planes[0].stride) * (buf.height - 1u) +
        static_cast<VkDeviceSize>(buf.width) * 4u;

    bool is_from_ahb_pool = false;
    size_t matched_pool_idx = SIZE_MAX;
    struct stat st{};
    const bool have_stat = (::fstat(buf.planes[0].fd.get(), &st) == 0);
    if (have_stat) {
        std::lock_guard<std::mutex> pool_lock(pool_mtx);
#ifdef __ANDROID__
        size_t ahb_idx = 0;
        is_from_ahb_pool = find_ahb_slot_by_stat(st, ahb_idx);
#endif
        if (!is_from_ahb_pool) {
            for (size_t i = 0; i < export_pool.size(); ++i) {
                auto& slot = export_pool[i];
                if (slot.occupied && slot.st_dev == st.st_dev && slot.st_ino == st.st_ino &&
                    required_span <= slot.size) {
                    matched_pool_idx = i;
                    slot.last_used = ++use_counter;
                    break;
                }
            }
        }
    }

    // Tier 1: Match zero-copy Adreno OPAQUE_FD buffer exported from our VkBuffer pool
    if (matched_pool_idx != SIZE_MAX) {
        VkImage tmp_img = VK_NULL_HANDLE;
        VkDeviceMemory tmp_mem = VK_NULL_HANDLE;
        if (!create_device_local_image(buf.width, buf.height, src_fmt, tmp_img, tmp_mem)) {
            return nullptr;
        }
        VkImageCacheEntry* victim = alloc_victim_entry();
        victim->uid = buf.uid;
        {
            std::lock_guard<std::mutex> pool_lock(pool_mtx);
            victim->last_used = ++use_counter;
            if (matched_pool_idx < export_pool.size()) {
                export_pool[matched_pool_idx].last_used = victim->last_used;
            }
        }
        victim->kind = CacheEntryKind::kPoolBuffer;
        victim->pool_index = matched_pool_idx;
        victim->image = tmp_img;
        victim->memory = tmp_mem;
        victim->format = src_fmt;
        victim->width = buf.width;
        victim->height = buf.height;
        victim->image_layout_initialized = false;
        victim->occupied = true;
        return victim;
    }

    // Tier 2A: Zero-CPU-copy DMA-BUF VkBuffer import (explicit linear or Wayshim AHB pool only)
    constexpr uint64_t kDrmFormatModLinear = 0ULL;
    if (has_dmabuf_ext && (buf.modifier == kDrmFormatModLinear || is_from_ahb_pool) &&
        (buf.planes[0].stride % 4u) == 0u) {
        UniqueFd dup_fd = buf.planes[0].fd.dup_cloexec();
        if (dup_fd.valid()) {
            const VkExternalMemoryHandleTypeFlagBits handle_type =
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

            VkExternalMemoryBufferCreateInfo ext_buf_info{};
            ext_buf_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
            ext_buf_info.handleTypes = static_cast<VkExternalMemoryHandleTypeFlags>(handle_type);

            VkBufferCreateInfo buf_info{};
            buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            buf_info.pNext = &ext_buf_info;
            buf_info.size = required_span;
            buf_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

            VkBuffer imp_buf = VK_NULL_HANDLE;
            if (vkCreateBuffer(device, &buf_info, nullptr, &imp_buf) == VK_SUCCESS) {
                VkMemoryRequirements mem_req{};
                vkGetBufferMemoryRequirements(device, imp_buf, &mem_req);
                uint32_t valid_mem_bits = mem_req.memoryTypeBits;
                bool fd_props_ok = true;
                if (get_memory_fd_props != nullptr) {
                    VkMemoryFdPropertiesKHR fd_props{};
                    fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
                    if (get_memory_fd_props(device, handle_type, dup_fd.get(), &fd_props) ==
                        VK_SUCCESS) {
                        valid_mem_bits &= fd_props.memoryTypeBits;
                    } else {
                        fd_props_ok = false;
                    }
                }
                uint32_t mem_type = fd_props_ok
                                        ? find_memory_type(mem_props, valid_mem_bits,
                                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                                        : UINT32_MAX;
                if (fd_props_ok && mem_type == UINT32_MAX) {
                    mem_type = find_memory_type(mem_props, valid_mem_bits, 0);
                }
                if (mem_type != UINT32_MAX) {
                    int raw_fd = dup_fd.release();
                    VkImportMemoryFdInfoKHR import_info{};
                    import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
                    import_info.handleType = handle_type;
                    import_info.fd = raw_fd;

                    VkMemoryDedicatedAllocateInfo ded_info{};
                    ded_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
                    ded_info.pNext = &import_info;
                    ded_info.buffer = imp_buf;

                    VkMemoryAllocateInfo alloc_info{};
                    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                    alloc_info.pNext = &ded_info;
                    alloc_info.allocationSize = std::max(required_span, mem_req.size);
                    alloc_info.memoryTypeIndex = mem_type;

                    VkDeviceMemory buf_mem = VK_NULL_HANDLE;
                    if (vkAllocateMemory(device, &alloc_info, nullptr, &buf_mem) == VK_SUCCESS) {
                        if (vkBindBufferMemory(device, imp_buf, buf_mem, 0) == VK_SUCCESS) {
                            VkImageCacheEntry* victim = alloc_victim_entry();
                            victim->uid = buf.uid;
                            {
                                std::lock_guard<std::mutex> pool_lock(pool_mtx);
                                victim->last_used = ++use_counter;
                            }
                            victim->kind = CacheEntryKind::kImportedBuffer;
                            victim->buffer = imp_buf;
                            victim->buffer_memory = buf_mem;
                            victim->format = src_fmt;
                            victim->width = buf.width;
                            victim->height = buf.height;
                            victim->image_layout_initialized = false;
                            victim->occupied = true;
                            return victim;
                        }
                        vkFreeMemory(device, buf_mem, nullptr);
                    } else {
                        ::close(raw_fd);
                    }
                }
                vkDestroyBuffer(device, imp_buf, nullptr);
            }
        }
    }

    // Tier 2B: Direct Vulkan external memory image import
    if (!is_from_ahb_pool && has_dmabuf_ext &&
        buf.modifier == kDrmFormatModLinear &&
        buf.planes[0].offset == 0u && buf.planes[0].stride == buf.width * 4u) {
        UniqueFd dup_fd = buf.planes[0].fd.dup_cloexec();
        if (dup_fd.valid()) {
            const VkExternalMemoryHandleTypeFlagBits handle_type =
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

            VkExternalMemoryImageCreateInfo ext_img_info{};
            ext_img_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
            ext_img_info.handleTypes = static_cast<VkExternalMemoryHandleTypeFlags>(handle_type);

            VkImageCreateInfo img_info{};
            img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            img_info.pNext = &ext_img_info;
            img_info.imageType = VK_IMAGE_TYPE_2D;
            img_info.format = src_fmt;
            img_info.extent = {buf.width, buf.height, 1};
            img_info.mipLevels = 1;
            img_info.arrayLayers = 1;
            img_info.samples = VK_SAMPLE_COUNT_1_BIT;
            img_info.tiling = VK_IMAGE_TILING_LINEAR;
            img_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            img_info.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;

            VkImage image = VK_NULL_HANDLE;
            if (vkCreateImage(device, &img_info, nullptr, &image) == VK_SUCCESS) {
                VkImageSubresource subres{};
                subres.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                VkSubresourceLayout layout{};
                vkGetImageSubresourceLayout(device, image, &subres, &layout);
                const bool pitch_match =
                    (layout.offset == 0u && layout.rowPitch == buf.planes[0].stride);
                VkMemoryRequirements mem_req{};
                vkGetImageMemoryRequirements(device, image, &mem_req);
                uint32_t valid_mem_bits = mem_req.memoryTypeBits;
                bool fd_props_ok = pitch_match;
                if (fd_props_ok && get_memory_fd_props != nullptr) {
                    VkMemoryFdPropertiesKHR fd_props{};
                    fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
                    if (get_memory_fd_props(device, handle_type, dup_fd.get(), &fd_props) ==
                        VK_SUCCESS) {
                        valid_mem_bits &= fd_props.memoryTypeBits;
                    } else {
                        fd_props_ok = false;
                    }
                }
                uint32_t mem_type = fd_props_ok
                                        ? find_memory_type(mem_props, valid_mem_bits,
                                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
                                        : UINT32_MAX;
                if (fd_props_ok && mem_type == UINT32_MAX) {
                    mem_type = find_memory_type(mem_props, valid_mem_bits, 0);
                }
                if (mem_type != UINT32_MAX) {
                    int raw_fd = dup_fd.release();
                    VkImportMemoryFdInfoKHR import_info{};
                    import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
                    import_info.handleType = handle_type;
                    import_info.fd = raw_fd;

                    VkMemoryDedicatedAllocateInfo ded_info{};
                    ded_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
                    ded_info.pNext = &import_info;
                    ded_info.image = image;

                    VkMemoryAllocateInfo alloc_info{};
                    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                    alloc_info.pNext = &ded_info;
                    alloc_info.allocationSize = mem_req.size;
                    alloc_info.memoryTypeIndex = mem_type;

                    VkDeviceMemory memory = VK_NULL_HANDLE;
                    if (vkAllocateMemory(device, &alloc_info, nullptr, &memory) == VK_SUCCESS) {
                        if (vkBindImageMemory(device, image, memory, 0) == VK_SUCCESS) {
                            VkImageCacheEntry* victim = alloc_victim_entry();
                            victim->uid = buf.uid;
                            {
                                std::lock_guard<std::mutex> pool_lock(pool_mtx);
                                victim->last_used = ++use_counter;
                            }
                            victim->kind = CacheEntryKind::kImportedImage;
                            victim->image = image;
                            victim->memory = memory;
                            victim->format = src_fmt;
                            victim->width = buf.width;
                            victim->height = buf.height;
                            victim->image_layout_initialized = false;
                            victim->occupied = true;
                            return victim;
                        }
                        vkFreeMemory(device, memory, nullptr);
                    } else {
                        ::close(raw_fd);
                    }
                }
                vkDestroyImage(device, image, nullptr);
            }
        }
    }

    // Tier 3: Universal persistent mmap + DMA_BUF_IOCTL_SYNC + GPU blit fallback
    const size_t map_len = static_cast<size_t>(required_span);
    void* ptr = ::mmap(nullptr, map_len, PROT_READ, MAP_SHARED, buf.planes[0].fd.get(), 0);
    if (ptr == MAP_FAILED || ptr == nullptr) {
        return nullptr;
    }
    VkImage tmp_img = VK_NULL_HANDLE;
    VkDeviceMemory tmp_mem = VK_NULL_HANDLE;
    if (!create_device_local_image(buf.width, buf.height, src_fmt, tmp_img, tmp_mem)) {
        (void)::munmap(ptr, map_len);
        return nullptr;
    }
    VkImageCacheEntry* victim = alloc_victim_entry();
    victim->uid = buf.uid;
    {
        std::lock_guard<std::mutex> pool_lock(pool_mtx);
        victim->last_used = ++use_counter;
    }
    victim->kind = CacheEntryKind::kMmapFallback;
    victim->image = tmp_img;
    victim->memory = tmp_mem;
    victim->format = src_fmt;
    victim->width = buf.width;
    victim->height = buf.height;
    victim->mmap_ptr = ptr;
    victim->mmap_size = map_len;
    victim->image_layout_initialized = false;
    victim->occupied = true;
    return victim;
}

bool VkRenderer::can_export_dmabuf() const noexcept {
    if (impl_ == nullptr) {
        return false;
    }
#ifdef __ANDROID__
    return true;
#else
    return impl_->device != VK_NULL_HANDLE &&
           impl_->has_ext_mem_fd && impl_->get_memory_fd != nullptr;
#endif
}

bool VkRenderer::export_shared_dmabuf(uint64_t min_bytes,
                                      UniqueFd& out_fd,
                                      uint64_t& out_actual_bytes) noexcept {
    out_fd.reset();
    out_actual_bytes = 0;
    if (impl_ == nullptr || min_bytes == 0u || min_bytes > kMaxExportBytes) {
        return false;
    }

#ifdef __ANDROID__
    if (impl_->desired_width > 0U && impl_->desired_height > 0U) {
        const uint64_t tight_bytes =
            static_cast<uint64_t>(impl_->desired_width) *
            static_cast<uint64_t>(impl_->desired_height) *
            static_cast<uint64_t>(4U);
        const uint64_t max_frame_bytes = std::min<uint64_t>(
            kMaxExportBytes,
            std::max<uint64_t>(tight_bytes * 2U,
                               tight_bytes + static_cast<uint64_t>(16U * 1024U * 1024U)));
        if (min_bytes >= tight_bytes && min_bytes <= max_frame_bytes) {
            if (impl_->export_ahb_dmabuf(min_bytes, out_fd, out_actual_bytes)) {
                return true;
            }
        }
    }
#endif

    if (impl_->device == VK_NULL_HANDLE || !impl_->has_ext_mem_fd ||
        impl_->get_memory_fd == nullptr) {
        return false;
    }

    size_t chosen_slot = SIZE_MAX;
    bool slot_occupied = false;
    uint64_t oldest_tick = UINT64_MAX;
    {
        std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
        std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
        for (size_t i = 0; i < impl_->export_pool.size(); ++i) {
            if (!impl_->export_pool[i].occupied) {
                chosen_slot = i;
                slot_occupied = false;
                break;
            }
            if (!impl_->is_pool_slot_referenced(i) &&
                impl_->export_pool[i].last_used < oldest_tick) {
                oldest_tick = impl_->export_pool[i].last_used;
                chosen_slot = i;
                slot_occupied = true;
            }
        }
    }
    if (chosen_slot == SIZE_MAX) {
        return false;
    }
    if (slot_occupied) {
        std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
        impl_->wait_in_flight_fences();
        std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
        if (!impl_->is_pool_slot_referenced(chosen_slot)) {
            impl_->destroy_export_slot(impl_->export_pool[chosen_slot]);
        } else {
            return false;
        }
    }

    const VkDeviceSize aligned_req =
        (static_cast<VkDeviceSize>(min_bytes) + 4095ULL) & ~static_cast<VkDeviceSize>(4095ULL);

    VkExternalMemoryBufferCreateInfo ext_buf_info{};
    ext_buf_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    ext_buf_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.pNext = &ext_buf_info;
    bci.size = aligned_req;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkBuffer shared_buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(impl_->device, &bci, nullptr, &shared_buf) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements bmr{};
    vkGetBufferMemoryRequirements(impl_->device, shared_buf, &bmr);
    const VkDeviceSize alloc_sz = std::max(aligned_req, bmr.size);

    uint32_t mt = find_memory_type(
        impl_->mem_props, bmr.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) {
        mt = find_memory_type(impl_->mem_props, bmr.memoryTypeBits,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (mt == UINT32_MAX) {
        mt = find_memory_type(impl_->mem_props, bmr.memoryTypeBits, 0);
    }
    if (mt == UINT32_MAX) {
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }

    VkExportMemoryAllocateInfo exp_ai{};
    exp_ai.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exp_ai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

    VkMemoryDedicatedAllocateInfo ded_ai{};
    ded_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    ded_ai.pNext = &exp_ai;
    ded_ai.buffer = shared_buf;

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = &ded_ai;
    mai.allocationSize = alloc_sz;
    mai.memoryTypeIndex = mt;

    VkDeviceMemory shared_mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(impl_->device, &mai, nullptr, &shared_mem) != VK_SUCCESS) {
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }
    if (vkBindBufferMemory(impl_->device, shared_buf, shared_mem, 0) != VK_SUCCESS) {
        vkFreeMemory(impl_->device, shared_mem, nullptr);
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }

    VkMemoryGetFdInfoKHR get_fd_info{};
    get_fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    get_fd_info.memory = shared_mem;
    get_fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

    int raw_fd = -1;
    if (impl_->get_memory_fd(impl_->device, &get_fd_info, &raw_fd) != VK_SUCCESS || raw_fd < 0) {
        vkFreeMemory(impl_->device, shared_mem, nullptr);
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }
    UniqueFd owned_fd(raw_fd);

    struct stat st{};
    if (::fstat(owned_fd.get(), &st) != 0) {
        vkFreeMemory(impl_->device, shared_mem, nullptr);
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }

    {
        std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
        auto& slot = impl_->export_pool[chosen_slot];
        slot.occupied = true;
        slot.st_dev = st.st_dev;
        slot.st_ino = st.st_ino;
        slot.last_used = ++impl_->use_counter;
        slot.size = alloc_sz;
        slot.buffer = shared_buf;
        slot.memory = shared_mem;
    }

    out_actual_bytes = static_cast<uint64_t>(alloc_sz);
    out_fd = std::move(owned_fd);
    return true;
}

std::vector<FormatModifier> VkRenderer::query_dmabuf_formats() const noexcept {
    constexpr uint64_t kModLinear = 0ULL;
    constexpr uint64_t kModInvalid = 0x00ffffffffffffffULL;
#ifdef __ANDROID__
    std::vector<FormatModifier> out;
    if (impl_ != nullptr && impl_->hdr_enabled) {
        out.push_back(FormatModifier{0x30334241u, kModLinear});
        out.push_back(FormatModifier{0x30334241u, kModInvalid});
        out.push_back(FormatModifier{0x30334258u, kModLinear});
        out.push_back(FormatModifier{0x30334258u, kModInvalid});
    }
    constexpr uint32_t kSdrFormats[] = {
        0x34324241u,  // ABGR8888
        0x34324258u,  // XBGR8888
        0x34325241u,  // ARGB8888
        0x34325258u,  // XRGB8888
    };
    for (uint32_t fmt : kSdrFormats) {
        out.push_back(FormatModifier{fmt, kModLinear});
        out.push_back(FormatModifier{fmt, kModInvalid});
    }
    return out;
#else
    constexpr uint32_t kFormats[] = {
        0x34324241u, 0x34324258u, 0x34325241u, 0x34325258u,
        0x30334241u, 0x30334258u, 0x30335241u, 0x30335258u,
    };
    std::vector<FormatModifier> out;
    out.reserve(sizeof(kFormats) / sizeof(kFormats[0]) * 2u);
    for (uint32_t fmt : kFormats) {
        out.push_back(FormatModifier{fmt, kModLinear});
        out.push_back(FormatModifier{fmt, kModInvalid});
    }
    return out;
#endif
}

void VkRenderer::register_dmabuf_uid(uint64_t uid, int dmabuf_fd) noexcept {
#ifdef __ANDROID__
    if (impl_ == nullptr || uid == 0ULL || dmabuf_fd < 0) {
        return;
    }
    struct stat st{};
    if (::fstat(dmabuf_fd, &st) != 0) {
        return;
    }
    std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
    size_t slot_idx = 0;
    if (!impl_->find_ahb_slot_by_stat(st, slot_idx)) {
        return;
    }
    for (auto& binding : impl_->uid_bindings) {
        if (!binding.occupied) {
            binding.occupied = true;
            binding.uid = uid;
            binding.slot_index = slot_idx;
            impl_->ahb_pool[slot_idx].wl_refs += 1U;
            impl_->ahb_pool[slot_idx].had_wl_binding = true;
            impl_->ahb_pool[slot_idx].last_used = ++impl_->use_counter;
            return;
        }
    }
#else
    (void)uid;
    (void)dmabuf_fd;
#endif
}

void VkRenderer::purge_buffer_uid(uint64_t uid) noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return;
    }
#ifdef __ANDROID__
    {
        std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
        for (auto& binding : impl_->uid_bindings) {
            if (binding.occupied && binding.uid == uid) {
                const size_t slot_idx = binding.slot_index;
                binding.occupied = false;
                binding.uid = 0;
                binding.slot_index = 0;
                if (slot_idx < impl_->ahb_pool.size()) {
                    auto& slot = impl_->ahb_pool[slot_idx];
                    if (slot.wl_refs > 0U) {
                        --slot.wl_refs;
                    }
                    if (slot.occupied && slot.wl_refs == 0U && slot.sf_refs == 0U) {
                        impl_->destroy_ahb_slot(slot);
                    }
                }
            }
        }
    }
#endif
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
    bool found_vk_cache = false;
    for (const auto& entry : impl_->cache) {
        if (entry.occupied && entry.uid == uid) {
            found_vk_cache = true;
            break;
        }
    }
    if (found_vk_cache) {
        impl_->wait_in_flight_fences();
        for (auto& entry : impl_->cache) {
            if (entry.occupied && entry.uid == uid) {
                impl_->destroy_cache_entry(entry, true);
            }
        }
    }
}

void VkRenderer::purge_all_images() noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return;
    }
    impl_->discard_pending_vk_job();
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
    vkDeviceWaitIdle(impl_->device);
    for (auto& entry : impl_->cache) {
        if (entry.occupied) {
            impl_->destroy_cache_entry(entry, false);
        }
    }
    std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
    for (auto& slot : impl_->export_pool) {
        if (slot.occupied) {
            impl_->destroy_export_slot(slot);
        }
    }
#ifdef __ANDROID__
    for (auto& binding : impl_->uid_bindings) {
        binding = UidAhbBinding{};
    }
    for (auto& slot : impl_->ahb_pool) {
        if (slot.occupied) {
            slot.wl_refs = 0U;
            if (slot.sf_refs == 0U) {
                impl_->destroy_ahb_slot(slot);
            } else {
                slot.had_wl_binding = true;
            }
        }
    }
#endif
}

}  // namespace wc

#endif  // WC_ENABLE_VULKAN
