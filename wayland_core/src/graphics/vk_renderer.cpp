#include "vk_renderer_internal.hpp"

#if WC_ENABLE_VULKAN

namespace wc {

void VkRenderer::Impl::destroy_swapchain_only() noexcept {
    if (device != VK_NULL_HANDLE) {
        if (swapchain != VK_NULL_HANDLE || !render_done_sems.empty()) {
            vkDeviceWaitIdle(device);
        }
        for (VkSemaphore sem : render_done_sems) {
            if (sem != VK_NULL_HANDLE) {
                vkDestroySemaphore(device, sem, nullptr);
            }
        }
        render_done_sems.clear();
        if (swapchain != VK_NULL_HANDLE) {
            vkDestroySwapchainKHR(device, swapchain, nullptr);
            swapchain = VK_NULL_HANDLE;
        }
    }
    swapchain_images.clear();
}

void VkRenderer::Impl::destroy_vk_surface_and_swapchain() noexcept {
    destroy_swapchain_only();
    if (instance != VK_NULL_HANDLE && surface != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
    }
    swapchain_dirty = false;
}

void VkRenderer::Impl::release_window_ref() noexcept {
#ifdef __ANDROID__
    if (current_window != nullptr) {
        ANativeWindow_release(current_window);
    }
#endif
    current_window = nullptr;
}

bool VkRenderer::Impl::build_swapchain(uint32_t req_width, uint32_t req_height) noexcept {
    if (device == VK_NULL_HANDLE || surface == VK_NULL_HANDLE) {
        return false;
    }
    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface, &caps) !=
        VK_SUCCESS) {
        return false;
    }
    uint32_t img_count = caps.minImageCount + 1u;
    if (caps.maxImageCount > 0u && img_count > caps.maxImageCount) {
        img_count = caps.maxImageCount;
    }

    uint32_t w = req_width > 0u ? req_width : caps.currentExtent.width;
    uint32_t h = req_height > 0u ? req_height : caps.currentExtent.height;
    if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width > 0u &&
        req_width == 0u) {
        w = caps.currentExtent.width;
        h = caps.currentExtent.height;
    }
    w = std::clamp(w, caps.minImageExtent.width, caps.maxImageExtent.width);
    h = std::clamp(h, caps.minImageExtent.height, caps.maxImageExtent.height);
    if (w == 0u || h == 0u) {
        return false;
    }

    VkFormat chosen_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkColorSpaceKHR chosen_cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
#ifdef __ANDROID__
    if (current_window != nullptr) {
        const int32_t win_fmt = ANativeWindow_getFormat(current_window);
        if ((hdr_enabled || win_fmt == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM) &&
            has_swapchain_colorspace) {
            uint32_t fmt_cnt = 0;
            vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &fmt_cnt, nullptr);
            std::vector<VkSurfaceFormatKHR> surf_fmts(fmt_cnt);
            if (fmt_cnt > 0u) {
                vkGetPhysicalDeviceSurfaceFormatsKHR(
                    physical_device, surface, &fmt_cnt, surf_fmts.data());
            }
            for (const auto& sf : surf_fmts) {
                if (sf.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
                    sf.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
                    chosen_fmt = sf.format;
                    chosen_cs = sf.colorSpace;
                    break;
                }
            }
        }
    }
#endif

    VkCompositeAlphaFlagBitsKHR comp_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) != 0u) {
        comp_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }

    VkPresentModeKHR chosen_present_mode = VK_PRESENT_MODE_FIFO_KHR;
    uint32_t pm_count = 0;
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(
            physical_device, surface, &pm_count, nullptr) == VK_SUCCESS &&
        pm_count > 0u) {
        std::vector<VkPresentModeKHR> modes(pm_count);
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(
                physical_device, surface, &pm_count, modes.data()) == VK_SUCCESS) {
            for (VkPresentModeKHR pm : modes) {
                if (pm == VK_PRESENT_MODE_MAILBOX_KHR) {
                    chosen_present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
                    break;
                }
            }
        }
    }

    VkSwapchainKHR old_sc = swapchain;
    if (old_sc != VK_NULL_HANDLE) {
        for (VkFence f : fences) {
            if (f != VK_NULL_HANDLE) {
                vkWaitForFences(device, 1, &f, VK_TRUE, UINT64_MAX);
            }
        }
        vkDeviceWaitIdle(device);
    }
    VkSwapchainCreateInfoKHR sc_info{};
    sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sc_info.surface = surface;
    sc_info.minImageCount = img_count;
    sc_info.imageFormat = chosen_fmt;
    sc_info.imageColorSpace = chosen_cs;
    sc_info.imageExtent = {w, h};
    sc_info.imageArrayLayers = 1;
    sc_info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc_info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sc_info.compositeAlpha = comp_alpha;
    sc_info.presentMode = chosen_present_mode;
    sc_info.clipped = VK_TRUE;
    sc_info.oldSwapchain = old_sc;

    VkSwapchainKHR new_sc = VK_NULL_HANDLE;
    VkResult sc_res = vkCreateSwapchainKHR(device, &sc_info, nullptr, &new_sc);
    if (sc_res != VK_SUCCESS) {
        vk_log("vkCreateSwapchainKHR failed: %d", static_cast<int>(sc_res));
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                            "vkCreateSwapchainKHR failed: %d", static_cast<int>(sc_res));
#endif
        return false;
    }

    if (old_sc != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(device, old_sc, nullptr);
    }
    swapchain = new_sc;
    swapchain_format = chosen_fmt;
    swapchain_colorspace = chosen_cs;
    swapchain_width = w;
    swapchain_height = h;
    swapchain_dirty = false;

    uint32_t actual_count = 0;
    vkGetSwapchainImagesKHR(device, swapchain, &actual_count, nullptr);
    swapchain_images.resize(actual_count);
    vkGetSwapchainImagesKHR(device, swapchain, &actual_count, swapchain_images.data());

    for (VkSemaphore sem : render_done_sems) {
        if (sem != VK_NULL_HANDLE) {
            vkDestroySemaphore(device, sem, nullptr);
        }
    }
    render_done_sems.assign(actual_count, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo sem_info{};
    sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (uint32_t i = 0; i < actual_count; ++i) {
        if (vkCreateSemaphore(device, &sem_info, nullptr, &render_done_sems[i]) != VK_SUCCESS) {
            return false;
        }
    }
    vk_log("build_swapchain OK %ux%u fmt=%d imgs=%u",
           swapchain_width, swapchain_height, static_cast<int>(chosen_fmt), actual_count);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                        "vk fallback build_swapchain OK %ux%u fmt=%d cs=%d imgs=%u",
                        swapchain_width, swapchain_height,
                        static_cast<int>(chosen_fmt), static_cast<int>(chosen_cs),
                        actual_count);
#endif
    return true;
}

bool VkRenderer::Impl::ensure_swapchain_ready() noexcept {
    if (device == VK_NULL_HANDLE || current_window == nullptr) {
        return false;
    }
    if (surface == VK_NULL_HANDLE) {
#ifdef __ANDROID__
        VkAndroidSurfaceCreateInfoKHR surf_info{};
        surf_info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        surf_info.window = current_window;
        VkResult surf_res = vkCreateAndroidSurfaceKHR(
            instance, &surf_info, nullptr, &surface);
        if (surf_res != VK_SUCCESS) {
            vk_log("vkCreateAndroidSurfaceKHR failed: %d", static_cast<int>(surf_res));
            __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                                "vkCreateAndroidSurfaceKHR failed: %d",
                                static_cast<int>(surf_res));
            return false;
        }
#else
        return false;
#endif
    }
    if (swapchain == VK_NULL_HANDLE || swapchain_dirty) {
        return build_swapchain(desired_width, desired_height);
    }
    return true;
}

void VkRenderer::Impl::destroy_staging_buffer() noexcept {
    if (staging_buf != VK_NULL_HANDLE) {
        vkDestroyBuffer(device, staging_buf, nullptr);
        staging_buf = VK_NULL_HANDLE;
    }
    if (staging_mem != VK_NULL_HANDLE) {
        vkFreeMemory(device, staging_mem, nullptr);
        staging_mem = VK_NULL_HANDLE;
    }
    staging_size = 0;
}

bool VkRenderer::Impl::ensure_staging_buffer(VkDeviceSize needed) noexcept {
    if (staging_buf != VK_NULL_HANDLE && staging_mem != VK_NULL_HANDLE && staging_size >= needed) {
        return true;
    }
    vkDeviceWaitIdle(device);
    destroy_staging_buffer();

    VkBufferCreateInfo buf_info{};
    buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    buf_info.size = needed;
    buf_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &buf_info, nullptr, &staging_buf) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements mem_req{};
    vkGetBufferMemoryRequirements(device, staging_buf, &mem_req);
    uint32_t mem_type = find_memory_type(
        mem_props, mem_req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mem_type == UINT32_MAX) {
        vkDestroyBuffer(device, staging_buf, nullptr);
        staging_buf = VK_NULL_HANDLE;
        return false;
    }

    VkMemoryAllocateInfo alloc_info{};
    alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc_info.allocationSize = mem_req.size;
    alloc_info.memoryTypeIndex = mem_type;
    if (vkAllocateMemory(device, &alloc_info, nullptr, &staging_mem) != VK_SUCCESS) {
        vkDestroyBuffer(device, staging_buf, nullptr);
        staging_buf = VK_NULL_HANDLE;
        return false;
    }
    if (vkBindBufferMemory(device, staging_buf, staging_mem, 0) != VK_SUCCESS) {
        vkFreeMemory(device, staging_mem, nullptr);
        staging_mem = VK_NULL_HANDLE;
        vkDestroyBuffer(device, staging_buf, nullptr);
        staging_buf = VK_NULL_HANDLE;
        return false;
    }
    staging_size = needed;
    return true;
}

bool VkRenderer::Impl::create_device_local_image(uint32_t w,
                               uint32_t h,
                               VkFormat fmt,
                               VkImage& out_img,
                               VkDeviceMemory& out_mem) noexcept {
    out_img = VK_NULL_HANDLE;
    out_mem = VK_NULL_HANDLE;
    VkImageCreateInfo img_info{};
    img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    img_info.imageType = VK_IMAGE_TYPE_2D;
    img_info.format = fmt;
    img_info.extent = {w, h, 1};
    img_info.mipLevels = 1;
    img_info.arrayLayers = 1;
    img_info.samples = VK_SAMPLE_COUNT_1_BIT;
    img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    img_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vkCreateImage(device, &img_info, nullptr, &out_img) != VK_SUCCESS) {
        return false;
    }
    VkMemoryRequirements mr{};
    vkGetImageMemoryRequirements(device, out_img, &mr);
    uint32_t mt = find_memory_type(mem_props, mr.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        mt = find_memory_type(mem_props, mr.memoryTypeBits, 0);
    }
    if (mt == UINT32_MAX) {
        vkDestroyImage(device, out_img, nullptr);
        out_img = VK_NULL_HANDLE;
        return false;
    }
    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    if (vkAllocateMemory(device, &mai, nullptr, &out_mem) != VK_SUCCESS) {
        vkDestroyImage(device, out_img, nullptr);
        out_img = VK_NULL_HANDLE;
        return false;
    }
    if (vkBindImageMemory(device, out_img, out_mem, 0) != VK_SUCCESS) {
        vkFreeMemory(device, out_mem, nullptr);
        vkDestroyImage(device, out_img, nullptr);
        out_mem = VK_NULL_HANDLE;
        out_img = VK_NULL_HANDLE;
        return false;
    }
    return true;
}
void VkRenderer::Impl::wait_in_flight_fences() noexcept {
    if (device == VK_NULL_HANDLE) {
        return;
    }
    std::array<VkFence, kMaxFramesInFlight> active{};
    uint32_t count = 0;
    for (VkFence f : fences) {
        if (f != VK_NULL_HANDLE) {
            active[count++] = f;
        }
    }
    if (count > 0U) {
        vkWaitForFences(device, count, active.data(), VK_TRUE, UINT64_MAX);
    }
}

void VkRenderer::Impl::recover_unsignaled_fence(size_t cur) noexcept {
    if (device == VK_NULL_HANDLE || cur >= fences.size()) {
        return;
    }
    if (fences[cur] != VK_NULL_HANDLE) {
        vkDestroyFence(device, fences[cur], nullptr);
        fences[cur] = VK_NULL_HANDLE;
    }
    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    (void)vkCreateFence(device, &fence_info, nullptr, &fences[cur]);
}

void VkRenderer::Impl::export_release_fence_if_supported(size_t idx, UniqueFd& out_release_fence) noexcept {
    if (!sem_exportable || get_semaphore_fd == nullptr ||
        idx >= export_sems.size() || export_sems[idx] == VK_NULL_HANDLE) {
        return;
    }
    VkSemaphoreGetFdInfoKHR sg_info{};
    sg_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
    sg_info.semaphore = export_sems[idx];
    sg_info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    int sync_fd = -1;
    if (get_semaphore_fd(device, &sg_info, &sync_fd) == VK_SUCCESS && sync_fd >= 0) {
        out_release_fence.reset(sync_fd);
    }
}

void VkRenderer::Impl::push_completed_ticket(uint64_t ticket_id, UniqueFd rel_fence) noexcept {
    if (sc_bridge == nullptr || ticket_id == 0ULL) {
        return;
    }
    std::lock_guard<std::mutex> lock(sc_bridge->mtx);
    if (sc_bridge->alive) {
        CompletedScanoutItem item{};
        item.ticket_id = ticket_id;
        item.release_fence = std::move(rel_fence);
        sc_bridge->completed.push_back(std::move(item));
        if (sc_bridge->wakeup != nullptr) {
            sc_bridge->wakeup->notify();
        }
    }
}

void VkRenderer::Impl::discard_pending_vk_job() noexcept {
    uint64_t dropped_ticket = 0ULL;
    {
        std::lock_guard<std::mutex> lock(vk_job_mtx);
        if (has_pending_vk_job) {
            dropped_ticket = pending_vk_job.ticket_id;
            pending_vk_job = VkRenderJob{};
            has_pending_vk_job = false;
        }
    }
    if (dropped_ticket != 0ULL) {
        push_completed_ticket(dropped_ticket, UniqueFd{});
    }
}

void VkRenderer::Impl::ensure_vk_worker_started() noexcept {
    if (vk_worker_started) {
        return;
    }
    vk_worker_stop = false;
    vk_worker_started = true;
    vk_worker_thread = std::thread([this]() noexcept { vk_worker_main(); });
}

void VkRenderer::Impl::stop_vk_worker() noexcept {
    discard_pending_vk_job();
    {
        std::lock_guard<std::mutex> lock(vk_job_mtx);
        vk_worker_stop = true;
    }
    vk_job_cv.notify_all();
    if (vk_worker_thread.joinable()) {
        vk_worker_thread.join();
    }
    vk_worker_started = false;
}


void VkRenderer::Impl::vk_worker_main() noexcept {
    for (;;) {
        VkRenderJob job{};
        {
            std::unique_lock<std::mutex> lock(vk_job_mtx);
            vk_job_cv.wait(lock, [this]() noexcept {
                return vk_worker_stop || has_pending_vk_job;
            });
            if (vk_worker_stop && !has_pending_vk_job) {
                break;
            }
            job = std::move(pending_vk_job);
            pending_vk_job = VkRenderJob{};
            has_pending_vk_job = false;
        }

        DmabufDesc desc{};
        desc.uid = job.buffer_uid;
        desc.width = job.width;
        desc.height = job.height;
        desc.format = job.format;
        desc.modifier = job.modifier;
        desc.num_planes = 1U;
        desc.y_invert = job.y_invert;
        desc.planes[0].fd = std::move(job.dmabuf_fd);
        desc.planes[0].offset = job.offset;
        desc.planes[0].stride = job.stride;

        UniqueFd out_rel{};
        {
            std::lock_guard<std::mutex> exec_lock(vk_exec_mtx);
            (void)render_frame_dmabuf(desc, std::move(job.acquire_fence), out_rel);
        }
        push_completed_ticket(job.ticket_id, std::move(out_rel));
    }
}

VkRenderer::~VkRenderer() noexcept {
    if (impl_ != nullptr) {
        impl_->stop_vk_worker();
#ifdef __ANDROID__
        impl_->retire_scanout_layer();
        impl_->parent_sc = nullptr;
        for (auto& slot : impl_->ahb_pool) {
            impl_->destroy_ahb_slot(slot);
        }
#endif
        for (ScanoutHoldNode* node : impl_->retiring_nodes) {
            if (node != nullptr) {
#ifdef __ANDROID__
                if (node->ahb != nullptr) {
                    AHardwareBuffer_release(node->ahb);
                    node->ahb = nullptr;
                }
#endif
                node->detach_listeners();
                delete node;
            }
        }
        impl_->retiring_nodes.clear();
        if (impl_->sc_bridge != nullptr) {
            {
                std::lock_guard<std::mutex> lock(impl_->sc_bridge->mtx);
                impl_->sc_bridge->alive = false;
                impl_->sc_bridge->wakeup = nullptr;
                impl_->sc_bridge->completed.clear();
            }
            impl_->sc_bridge->release();
            impl_->sc_bridge = nullptr;
        }
        purge_all_images();
        impl_->destroy_vk_surface_and_swapchain();
        impl_->release_window_ref();
        if (impl_->device != VK_NULL_HANDLE) {
            if (impl_->staging_buf != VK_NULL_HANDLE) {
                vkDestroyBuffer(impl_->device, impl_->staging_buf, nullptr);
            }
            if (impl_->staging_mem != VK_NULL_HANDLE) {
                vkFreeMemory(impl_->device, impl_->staging_mem, nullptr);
            }
            for (VkSemaphore sem : impl_->acquire_sems) {
                if (sem != VK_NULL_HANDLE) {
                    vkDestroySemaphore(impl_->device, sem, nullptr);
                }
            }
            for (VkSemaphore sem : impl_->export_sems) {
                if (sem != VK_NULL_HANDLE) {
                    vkDestroySemaphore(impl_->device, sem, nullptr);
                }
            }
            for (VkSemaphore sem : impl_->img_avail_sems) {
                if (sem != VK_NULL_HANDLE) {
                    vkDestroySemaphore(impl_->device, sem, nullptr);
                }
            }
            for (VkFence f : impl_->fences) {
                if (f != VK_NULL_HANDLE) {
                    vkDestroyFence(impl_->device, f, nullptr);
                }
            }
            if (impl_->cmd_pool != VK_NULL_HANDLE) {
                vkDestroyCommandPool(impl_->device, impl_->cmd_pool, nullptr);
            }
            vkDestroyDevice(impl_->device, nullptr);
        }
        if (impl_->instance != VK_NULL_HANDLE) {
            vkDestroyInstance(impl_->instance, nullptr);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool VkRenderer::init_display() noexcept {
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }

    impl->sc_bridge = new (std::nothrow) ScanoutCompletionBridge();
    if (impl->sc_bridge == nullptr) {
        delete impl;
        return false;
    }

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "wayland_core";
    app_info.apiVersion = VK_API_VERSION_1_1;

    uint32_t inst_ext_count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &inst_ext_count, nullptr);
    std::vector<VkExtensionProperties> avail_inst_exts(inst_ext_count);
    if (inst_ext_count > 0u) {
        vkEnumerateInstanceExtensionProperties(nullptr, &inst_ext_count, avail_inst_exts.data());
    }
    auto has_inst_ext = [&](const char* name) noexcept {
        for (const auto& e : avail_inst_exts) {
            if (std::strcmp(e.extensionName, name) == 0) {
                return true;
            }
        }
        return false;
    };

    std::vector<const char*> inst_exts;
    inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#ifdef __ANDROID__
    inst_exts.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#endif
    if (has_inst_ext(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) {
        inst_exts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        impl->has_swapchain_colorspace = true;
    }

    VkInstanceCreateInfo inst_info{};
    inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_info.pApplicationInfo = &app_info;
    inst_info.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
    inst_info.ppEnabledExtensionNames = inst_exts.data();

    VkResult res_inst = vkCreateInstance(&inst_info, nullptr, &impl->instance);
    if (res_inst != VK_SUCCESS) {
        vk_log("vkCreateInstance failed: %d", static_cast<int>(res_inst));
        impl->sc_bridge->release();
        impl->sc_bridge = nullptr;
        delete impl;
        return false;
    }

    uint32_t gpu_count = 0;
    vkEnumeratePhysicalDevices(impl->instance, &gpu_count, nullptr);
    if (gpu_count == 0u) {
        vkDestroyInstance(impl->instance, nullptr);
        impl->sc_bridge->release();
        impl->sc_bridge = nullptr;
        delete impl;
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(gpu_count);
    vkEnumeratePhysicalDevices(impl->instance, &gpu_count, gpus.data());
    impl->physical_device = gpus[0];
    vkGetPhysicalDeviceMemoryProperties(impl->physical_device, &impl->mem_props);

    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(impl->physical_device, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(impl->physical_device, &qf_count, qfs.data());
    impl->queue_family = 0;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0u) {
            impl->queue_family = i;
            break;
        }
    }

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo q_info{};
    q_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    q_info.queueFamilyIndex = impl->queue_family;
    q_info.queueCount = 1;
    q_info.pQueuePriorities = &q_prio;

    uint32_t dev_ext_count = 0;
    vkEnumerateDeviceExtensionProperties(impl->physical_device, nullptr, &dev_ext_count, nullptr);
    std::vector<VkExtensionProperties> avail_dev_exts(dev_ext_count);
    if (dev_ext_count > 0u) {
        vkEnumerateDeviceExtensionProperties(
            impl->physical_device, nullptr, &dev_ext_count, avail_dev_exts.data());
    }
    auto has_dev_ext = [&](const char* name) noexcept {
        for (const auto& e : avail_dev_exts) {
            if (std::strcmp(e.extensionName, name) == 0) {
                return true;
            }
        }
        return false;
    };

    std::vector<const char*> dev_exts;
    dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (has_dev_ext(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
    }
    if (has_dev_ext(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
    }
    if (has_dev_ext(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
    }
    if (has_dev_ext(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        impl->has_ext_mem_fd = true;
    }
    if (has_dev_ext(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
        dev_exts.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        impl->has_dmabuf_ext = true;
    }
    if (has_dev_ext(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME) &&
        has_dev_ext(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME);
        dev_exts.push_back(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
        impl->has_ext_sem_fd = true;
    }

    VkDeviceCreateInfo dev_info{};
    dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dev_info.queueCreateInfoCount = 1;
    dev_info.pQueueCreateInfos = &q_info;
    dev_info.enabledExtensionCount = static_cast<uint32_t>(dev_exts.size());
    dev_info.ppEnabledExtensionNames = dev_exts.data();

    VkResult res_dev = vkCreateDevice(impl->physical_device, &dev_info, nullptr, &impl->device);
    if (res_dev != VK_SUCCESS) {
        vk_log("vkCreateDevice failed: %d", static_cast<int>(res_dev));
        vkDestroyInstance(impl->instance, nullptr);
        impl->sc_bridge->release();
        impl->sc_bridge = nullptr;
        delete impl;
        return false;
    }
    vkGetDeviceQueue(impl->device, impl->queue_family, 0, &impl->queue);

    if (impl->has_ext_mem_fd) {
        impl->get_memory_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
            vkGetDeviceProcAddr(impl->device, "vkGetMemoryFdKHR"));
        impl->get_memory_fd_props = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
            vkGetDeviceProcAddr(impl->device, "vkGetMemoryFdPropertiesKHR"));
    }
    if (impl->has_ext_sem_fd) {
        impl->get_semaphore_fd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
            vkGetDeviceProcAddr(impl->device, "vkGetSemaphoreFdKHR"));
        impl->import_semaphore_fd = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
            vkGetDeviceProcAddr(impl->device, "vkImportSemaphoreFdKHR"));
        VkPhysicalDeviceExternalSemaphoreInfo ext_sem_info{};
        ext_sem_info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
        ext_sem_info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkExternalSemaphoreProperties ext_sem_props{};
        ext_sem_props.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
        vkGetPhysicalDeviceExternalSemaphoreProperties(
            impl->physical_device, &ext_sem_info, &ext_sem_props);
        if ((ext_sem_props.externalSemaphoreFeatures &
             VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0u &&
            impl->get_semaphore_fd != nullptr) {
            impl->sem_exportable = true;
        }
        if ((ext_sem_props.externalSemaphoreFeatures &
             VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0u &&
            impl->import_semaphore_fd != nullptr) {
            impl->sem_importable = true;
        }
    }

    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = impl->queue_family;
    if (vkCreateCommandPool(impl->device, &pool_info, nullptr, &impl->cmd_pool) != VK_SUCCESS) {
        vkDestroyDevice(impl->device, nullptr);
        impl->device = VK_NULL_HANDLE;
        vkDestroyInstance(impl->instance, nullptr);
        impl->instance = VK_NULL_HANDLE;
        impl->sc_bridge->release();
        impl->sc_bridge = nullptr;
        delete impl;
        return false;
    }

    VkCommandBufferAllocateInfo cb_info{};
    cb_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cb_info.commandPool = impl->cmd_pool;
    cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb_info.commandBufferCount = static_cast<uint32_t>(kMaxFramesInFlight);
    vkAllocateCommandBuffers(impl->device, &cb_info, impl->cmd_bufs.data());

    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (size_t i = 0; i < kMaxFramesInFlight; ++i) {
        vkCreateFence(impl->device, &fence_info, nullptr, &impl->fences[i]);
    }

    VkSemaphoreCreateInfo sem_info{};
    sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (size_t i = 0; i < kMaxFramesInFlight; ++i) {
        vkCreateSemaphore(impl->device, &sem_info, nullptr, &impl->img_avail_sems[i]);
        if (impl->sem_importable) {
            if (vkCreateSemaphore(impl->device, &sem_info, nullptr, &impl->acquire_sems[i]) != VK_SUCCESS) {
                impl->acquire_sems[i] = VK_NULL_HANDLE;
                impl->sem_importable = false;
            }
        }
        if (impl->sem_exportable) {
            VkExportSemaphoreCreateInfo exp_sem_info{};
            exp_sem_info.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
            exp_sem_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            VkSemaphoreCreateInfo exp_ci{};
            exp_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            exp_ci.pNext = &exp_sem_info;
            if (vkCreateSemaphore(impl->device, &exp_ci, nullptr, &impl->export_sems[i]) != VK_SUCCESS) {
                impl->export_sems[i] = VK_NULL_HANDLE;
                impl->sem_exportable = false;
            }
        }
    }

    impl_ = impl;
    vk_log("init_display OK");
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                        "vk+sc init_display OK (ext_mem_fd=%d dmabuf=%d sync_fd=%d)",
                        impl->has_ext_mem_fd ? 1 : 0,
                        impl->has_dmabuf_ext ? 1 : 0,
                        impl->sem_exportable ? 1 : 0);
#endif
    return true;
}

void VkRenderer::bind_wakeup(WakeupEventFd* wakeup) noexcept {
    if (impl_ != nullptr && impl_->sc_bridge != nullptr) {
        std::lock_guard<std::mutex> lock(impl_->sc_bridge->mtx);
        impl_->sc_bridge->wakeup = wakeup;
    }
}

void VkRenderer::configure_target(uint32_t width,
                                   uint32_t height,
                                   uint32_t refresh_mhz,
                                   bool hdr_enabled) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    if (width > 0U && height > 0U) {
        impl_->desired_width = width;
        impl_->desired_height = height;
        if (impl_->dst_width == 0U || impl_->dst_height == 0U) {
            impl_->dst_width = width;
            impl_->dst_height = height;
        }
    }
    if (refresh_mhz > 0U) {
        impl_->desired_refresh_mhz = refresh_mhz;
    }
    impl_->hdr_enabled = hdr_enabled;
}

bool VkRenderer::is_ready() const noexcept {
    return impl_ != nullptr && impl_->device != VK_NULL_HANDLE;
}

bool VkRenderer::has_window() const noexcept {
    return impl_ != nullptr &&
           (impl_->current_window != nullptr || impl_->parent_sc != nullptr);
}

bool VkRenderer::submit_vk_frame(PendingCommit& commit) noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE || !commit.has_dmabuf) {
        return false;
    }
    const DmabufDesc& buf = commit.dmabuf;
    if (buf.num_planes == 0U || !buf.planes[0].fd.valid() ||
        buf.width == 0U || buf.height == 0U) {
        return false;
    }

    UniqueFd dup_fd = buf.planes[0].fd.dup_cloexec();
    if (!dup_fd.valid()) {
        return false;
    }

    auto* node = new (std::nothrow) ScanoutHoldNode();
    if (node == nullptr) {
        return false;
    }

#ifdef __ANDROID__
    /* Retire any active SurfaceControl scanout layer on the Wayland event loop
     * thread so retiring_nodes, next_ticket_id, and wl_listener stay single-threaded. */
    if (impl_->sc_layer != nullptr) {
        std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
        impl_->retire_scanout_layer();
    }
#endif

    const uint64_t tid = ++impl_->next_ticket_id;
    node->ticket_id = tid;
    node->buffer_uid = commit.buffer_uid;
    node->ahb_slot_index = SIZE_MAX;
    node->attach_resources(commit.buffer_res, commit.release_res);
    commit.buffer_res = nullptr;
    commit.release_res = nullptr;
    impl_->retiring_nodes.push_back(node);

    impl_->ensure_vk_worker_started();

    VkRenderJob job{};
    job.ticket_id = tid;
    job.buffer_uid = buf.uid;
    job.width = buf.width;
    job.height = buf.height;
    job.format = buf.format;
    job.modifier = buf.modifier;
    job.offset = buf.planes[0].offset;
    job.stride = buf.planes[0].stride;
    job.y_invert = buf.y_invert;
    job.dmabuf_fd = std::move(dup_fd);
    job.acquire_fence = std::move(commit.acquire_fence);
    if (!job.acquire_fence.valid() && buf.planes[0].fd.valid()) {
        job.acquire_fence = export_dmabuf_read_sync_file(buf.planes[0].fd.get());
    }

    uint64_t superseded_ticket = 0ULL;
    {
        std::lock_guard<std::mutex> lock(impl_->vk_job_mtx);
        if (impl_->has_pending_vk_job) {
            superseded_ticket = impl_->pending_vk_job.ticket_id;
        }
        impl_->pending_vk_job = std::move(job);
        impl_->has_pending_vk_job = true;
    }
    impl_->vk_job_cv.notify_one();

    if (superseded_ticket != 0ULL) {
        impl_->push_completed_ticket(superseded_ticket, UniqueFd{});
    }
    return true;
}

bool VkRenderer::Impl::render_frame_dmabuf(const DmabufDesc& buf,
                                            UniqueFd acquire_fence,
                                            UniqueFd& out_release_fence) noexcept {
    out_release_fence.reset();
    if (device == VK_NULL_HANDLE) {
        return false;
    }

    if (!ensure_swapchain_ready()) {
        return false;
    }

    VkImageCacheEntry* src = get_or_import_entry(buf);
    if (src == nullptr) {
        return false;
    }

    const size_t cur = frame_idx;
    vkWaitForFences(device, 1, &fences[cur], VK_TRUE, UINT64_MAX);

    if (src->kind == CacheEntryKind::kMmapFallback) {
        const size_t other = (cur + 1u) % kMaxFramesInFlight;
        vkWaitForFences(device, 1, &fences[other], VK_TRUE, UINT64_MAX);
        const VkDeviceSize needed =
            static_cast<VkDeviceSize>(buf.width) * buf.height * 4u;
        if (!ensure_staging_buffer(needed)) {
            return false;
        }
        void* mapped = nullptr;
        if (vkMapMemory(device, staging_mem, 0, needed, 0, &mapped) != VK_SUCCESS ||
            mapped == nullptr) {
            return false;
        }
        dmabuf_sync_read(buf.planes[0].fd.get(), true);
        const auto* src_base = static_cast<const uint8_t*>(src->mmap_ptr) + buf.planes[0].offset;
        auto* dst_base = static_cast<uint8_t*>(mapped);
        const size_t row_bytes = static_cast<size_t>(buf.width) * 4u;
        if (buf.planes[0].stride == buf.width * 4u) {
            std::memcpy(dst_base, src_base, row_bytes * buf.height);
        } else {
            for (uint32_t y = 0; y < buf.height; ++y) {
                std::memcpy(dst_base + static_cast<size_t>(y) * row_bytes,
                            src_base + static_cast<size_t>(y) * buf.planes[0].stride,
                            row_bytes);
            }
        }
        dmabuf_sync_read(buf.planes[0].fd.get(), false);
        vkUnmapMemory(device, staging_mem);
    }

    uint32_t img_idx = 0;
    VkResult res = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX,
                                         img_avail_sems[cur], VK_NULL_HANDLE, &img_idx);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!build_swapchain(desired_width, desired_height)) {
            return false;
        }
        res = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX,
                                    img_avail_sems[cur], VK_NULL_HANDLE, &img_idx);
    }
    if ((res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) ||
        img_idx >= swapchain_images.size() ||
        img_idx >= render_done_sems.size()) {
        return false;
    }

    VkImage dst = swapchain_images[img_idx];
    const bool direct_match = !buf.y_invert &&
                              src->format == swapchain_format &&
                              src->width == swapchain_width &&
                              src->height == swapchain_height;
    if ((src->kind == CacheEntryKind::kPoolBuffer ||
         src->kind == CacheEntryKind::kImportedBuffer ||
         src->kind == CacheEntryKind::kMmapFallback) &&
        !direct_match && src->image == VK_NULL_HANDLE) {
        if (!create_device_local_image(src->width, src->height, src->format,
                                              src->image, src->memory)) {
            return false;
        }
    }

    vkResetFences(device, 1, &fences[cur]);

    VkCommandBuffer cmd = cmd_bufs[cur];
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin_info);

    if (src->kind == CacheEntryKind::kPoolBuffer ||
        src->kind == CacheEntryKind::kImportedBuffer ||
        src->kind == CacheEntryKind::kMmapFallback) {
        VkBuffer src_vk_buf = VK_NULL_HANDLE;
        if (src->kind == CacheEntryKind::kPoolBuffer) {
            std::lock_guard<std::mutex> pool_lock(pool_mtx);
            src_vk_buf = export_pool[src->pool_index].buffer;
        } else if (src->kind == CacheEntryKind::kImportedBuffer) {
            src_vk_buf = src->buffer;
        } else {
            src_vk_buf = staging_buf;
        }
        VkBufferImageCopy buf_copy{};
        if (src->kind == CacheEntryKind::kPoolBuffer ||
            src->kind == CacheEntryKind::kImportedBuffer) {
            buf_copy.bufferOffset = buf.planes[0].offset;
            buf_copy.bufferRowLength = buf.planes[0].stride / 4u;
        }
        buf_copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        buf_copy.imageExtent = {src->width, src->height, 1};

        if (direct_match) {
            cmd_image_barrier(cmd,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              dst, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_IMAGE_LAYOUT_UNDEFINED,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

            vkCmdCopyBufferToImage(cmd, src_vk_buf, dst,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &buf_copy);
        } else {
            const VkImageMemoryBarrier pre_barriers[2] = {
                make_image_barrier(src->image, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
                make_image_barrier(dst, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                   VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
            };
            vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, pre_barriers);

            vkCmdCopyBufferToImage(cmd, src_vk_buf, src->image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &buf_copy);

            cmd_image_barrier(cmd,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              src->image, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_ACCESS_TRANSFER_READ_BIT,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

            cmd_blit_image(cmd, src->image, src->width, src->height,
                           dst, swapchain_width, swapchain_height, buf.y_invert);
        }
    } else {
        const VkImageLayout src_old_layout =
            src->image_layout_initialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                          : VK_IMAGE_LAYOUT_PREINITIALIZED;
        const VkImageMemoryBarrier barriers[2] = {
            make_image_barrier(src->image, 0, VK_ACCESS_TRANSFER_READ_BIT,
                               src_old_layout,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
            make_image_barrier(dst, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_IMAGE_LAYOUT_UNDEFINED,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
        };
        src->image_layout_initialized = true;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, barriers);

        if (direct_match) {
            VkImageCopy copy{};
            copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.extent = {src->width, src->height, 1};
            vkCmdCopyImage(cmd,
                           src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &copy);
        } else {
            cmd_blit_image(cmd, src->image, src->width, src->height,
                           dst, swapchain_width, swapchain_height, buf.y_invert);
        }
    }

    cmd_image_barrier(cmd,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                      dst, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    vkEndCommandBuffer(cmd);

    const std::array<VkSemaphore, 2> sig_sems = {
        render_done_sems[img_idx],
        export_sems[cur],
    };
    const uint32_t sig_count =
        (sem_exportable && export_sems[cur] != VK_NULL_HANDLE) ? 2u : 1u;

    std::array<VkSemaphore, 2> wait_sems = {
        img_avail_sems[cur],
        VK_NULL_HANDLE,
    };
    const std::array<VkPipelineStageFlags, 2> wait_stages = {
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
    };
    uint32_t wait_count = 1u;
    if (acquire_fence.valid() && sem_importable &&
        import_semaphore_fd != nullptr && acquire_sems[cur] != VK_NULL_HANDLE) {
        VkImportSemaphoreFdInfoKHR imp_sem{};
        imp_sem.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
        imp_sem.semaphore = acquire_sems[cur];
        imp_sem.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        imp_sem.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        imp_sem.fd = acquire_fence.get();
        if (import_semaphore_fd(device, &imp_sem) == VK_SUCCESS) {
            (void)acquire_fence.release();
            wait_sems[1] = acquire_sems[cur];
            wait_count = 2u;
        }
    }

    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.waitSemaphoreCount = wait_count;
    submit_info.pWaitSemaphores = wait_sems.data();
    submit_info.pWaitDstStageMask = wait_stages.data();
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    submit_info.signalSemaphoreCount = sig_count;
    submit_info.pSignalSemaphores = sig_sems.data();

    if (vkQueueSubmit(queue, 1, &submit_info, fences[cur]) != VK_SUCCESS) {
        recover_unsignaled_fence(cur);
        return false;
    }

    if (sig_count == 2u) {
        export_release_fence_if_supported(cur, out_release_fence);
    }

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &render_done_sems[img_idx];
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &swapchain;
    present_info.pImageIndices = &img_idx;

    res = vkQueuePresentKHR(queue, &present_info);
    frame_idx = (cur + 1u) % kMaxFramesInFlight;
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        swapchain_dirty = true;
    }
    if ((vk_frames++ % 120u) == 0u || (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)) {
        vk_log("vk fallback present res=%d kind=%u (%ux%u)",
               static_cast<int>(res), static_cast<unsigned>(src->kind), src->width, src->height);
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                            "vk fallback present res=%d kind=%u (%ux%u)",
                            static_cast<int>(res), static_cast<unsigned>(src->kind),
                            src->width, src->height);
#endif
    }
    return res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR || res == VK_ERROR_OUT_OF_DATE_KHR;
}

bool VkRenderer::render_shm_frame(const uint8_t* data,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t stride,
                                   uint32_t format) noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE || data == nullptr ||
        width == 0u || height == 0u || stride < width * 4u) {
        return false;
    }
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);

#ifdef __ANDROID__
    if (impl_->sc_layer != nullptr) {
        impl_->retire_scanout_layer();
    }
#endif
    if (!impl_->ensure_swapchain_ready()) {
        return false;
    }

    const size_t cur = impl_->frame_idx;
    const size_t other = (cur + 1u) % kMaxFramesInFlight;
    vkWaitForFences(impl_->device, 1, &impl_->fences[cur], VK_TRUE, UINT64_MAX);
    vkWaitForFences(impl_->device, 1, &impl_->fences[other], VK_TRUE, UINT64_MAX);

    uint32_t img_idx = 0;
    VkResult res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                         impl_->img_avail_sems[cur], VK_NULL_HANDLE, &img_idx);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!impl_->build_swapchain(impl_->desired_width, impl_->desired_height)) {
            return false;
        }
        res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                    impl_->img_avail_sems[cur], VK_NULL_HANDLE, &img_idx);
    }
    if ((res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) ||
        img_idx >= impl_->swapchain_images.size() ||
        img_idx >= impl_->render_done_sems.size()) {
        return false;
    }

    const uint32_t copy_w = std::min(width, impl_->swapchain_width);
    const uint32_t copy_h = std::min(height, impl_->swapchain_height);
    const VkDeviceSize needed = static_cast<VkDeviceSize>(copy_w) * copy_h * 4u;

    if (!impl_->ensure_staging_buffer(needed)) {
        return false;
    }

    void* mapped = nullptr;
    if (vkMapMemory(impl_->device, impl_->staging_mem, 0, needed, 0, &mapped) != VK_SUCCESS ||
        mapped == nullptr) {
        return false;
    }
    const bool is_bgra = (format == 0u || format == 1u);
    const bool force_opaque = (format == 1u);
    auto* dst_bytes = static_cast<uint8_t*>(mapped);
    for (uint32_t y = 0; y < copy_h; ++y) {
        const uint8_t* src_row = data + static_cast<size_t>(y) * stride;
        uint8_t* dst_row = dst_bytes + static_cast<size_t>(y) * copy_w * 4u;
        if (!is_bgra) {
            std::memcpy(dst_row, src_row, static_cast<size_t>(copy_w) * 4u);
        } else {
            for (uint32_t x = 0; x < copy_w; ++x) {
                const uint8_t* s = src_row + static_cast<size_t>(x) * 4u;
                uint8_t* d = dst_row + static_cast<size_t>(x) * 4u;
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = force_opaque ? 0xFFu : s[3];
            }
        }
    }
    vkUnmapMemory(impl_->device, impl_->staging_mem);

    vkResetFences(impl_->device, 1, &impl_->fences[cur]);

    VkImage dst = impl_->swapchain_images[img_idx];
    VkCommandBuffer cmd = impl_->cmd_bufs[cur];
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin_info);

    cmd_image_barrier(cmd,
                      VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      dst, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                      VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {copy_w, copy_h, 1};
    vkCmdCopyBufferToImage(cmd, impl_->staging_buf, dst,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    cmd_image_barrier(cmd,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                      dst, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    vkEndCommandBuffer(cmd);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &impl_->img_avail_sems[cur];
    submit_info.pWaitDstStageMask = &wait_stage;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    submit_info.signalSemaphoreCount = 1;
    submit_info.pSignalSemaphores = &impl_->render_done_sems[img_idx];
    if (vkQueueSubmit(impl_->queue, 1, &submit_info, impl_->fences[cur]) != VK_SUCCESS) {
        impl_->recover_unsignaled_fence(cur);
        return false;
    }

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &impl_->render_done_sems[img_idx];
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &impl_->swapchain;
    present_info.pImageIndices = &img_idx;
    res = vkQueuePresentKHR(impl_->queue, &present_info);
    impl_->frame_idx = (cur + 1u) % kMaxFramesInFlight;
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        impl_->swapchain_dirty = true;
    }

    if ((impl_->shm_frames++ % 120u) == 0u || (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)) {
        vk_log("shm present res=%d (%ux%u fmt=%u)", static_cast<int>(res), copy_w, copy_h, format);
    }
    return res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR || res == VK_ERROR_OUT_OF_DATE_KHR;
}

void VkRenderer::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->discard_pending_vk_job();
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
    for (ScanoutHoldNode* node : impl_->retiring_nodes) {
        if (node != nullptr) {
            node->detach_listeners();
            node->buffer_res = nullptr;
            node->release_res = nullptr;
        }
    }
#ifdef __ANDROID__
    if (impl_->latched_node != nullptr) {
        impl_->latched_node->detach_listeners();
        impl_->latched_node->buffer_res = nullptr;
        impl_->latched_node->release_res = nullptr;
    }
    impl_->retire_scanout_layer();
#endif
}

}  // namespace wc

#else  // !WC_ENABLE_VULKAN

namespace wc {
struct VkRenderer::Impl {};
VkRenderer::~VkRenderer() noexcept {
    delete impl_;
    impl_ = nullptr;
}
bool VkRenderer::init_display() noexcept { return false; }
void VkRenderer::bind_wakeup(WakeupEventFd*) noexcept {}
void VkRenderer::configure_target(uint32_t, uint32_t, uint32_t, bool) noexcept {}
bool VkRenderer::is_ready() const noexcept { return false; }
bool VkRenderer::has_window() const noexcept { return false; }
bool VkRenderer::can_export_dmabuf() const noexcept { return false; }
bool VkRenderer::export_shared_dmabuf(uint64_t, UniqueFd& out_fd, uint64_t& out_actual_bytes) noexcept {
    out_fd.reset();
    out_actual_bytes = 0;
    return false;
}
std::vector<FormatModifier> VkRenderer::query_dmabuf_formats() const noexcept { return {}; }
wc_status_t VkRenderer::set_window(ANativeWindow* window, uint32_t, uint32_t) noexcept {
    return window == nullptr ? WC_OK : WC_ERR_EGL;
}
wc_status_t VkRenderer::set_surface_control(ASurfaceControl* sc, ANativeWindow* window,
                                             uint32_t, uint32_t, uint32_t, uint32_t,
                                             uint32_t, bool) noexcept {
    return (sc == nullptr && window == nullptr) ? WC_OK : WC_ERR_EGL;
}
void VkRenderer::notify_output_resize(uint32_t, uint32_t, uint32_t) noexcept {}
void VkRenderer::set_output_viewport(uint32_t, uint32_t) noexcept {}
void VkRenderer::register_dmabuf_uid(uint64_t, int) noexcept {}
bool VkRenderer::try_direct_scanout(PendingCommit&) noexcept { return false; }
bool VkRenderer::submit_vk_frame(PendingCommit&) noexcept { return false; }
void VkRenderer::drain_scanout_releases(ExplicitSyncManager*) noexcept {}
bool VkRenderer::render_shm_frame(const uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t) noexcept {
    return false;
}
void VkRenderer::purge_buffer_uid(uint64_t) noexcept {}
void VkRenderer::purge_all_images() noexcept {}
void VkRenderer::on_client_disconnected() noexcept {}
}  // namespace wc

#endif  // WC_ENABLE_VULKAN
