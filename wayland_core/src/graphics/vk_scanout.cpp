#include "vk_renderer_internal.hpp"

#if WC_ENABLE_VULKAN

namespace wc {

#ifdef __ANDROID__
void on_sf_transaction_complete(void* context, ASurfaceTransactionStats* stats) noexcept {
    auto* ctx = static_cast<TxnCompleteCtx*>(context);
    if (ctx == nullptr) {
        return;
    }
    int rel_fd = -1;
    if (stats != nullptr && ctx->ticket_id != 0ULL) {
        ASurfaceControl** scs = nullptr;
        size_t sc_count = 0;
        ASurfaceTransactionStats_getASurfaceControls(stats, &scs, &sc_count);
        if (scs != nullptr) {
            for (size_t i = 0; i < sc_count; ++i) {
                if (scs[i] != nullptr) {
                    int fd = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, scs[i]);
                    if (fd >= 0) {
                        if (rel_fd < 0) {
                            rel_fd = fd;
                        } else {
                            ::close(fd);
                        }
                    }
                }
            }
            ASurfaceTransactionStats_releaseASurfaceControls(scs);
        }
    }
    UniqueFd owned_rel(rel_fd);
    if (ctx->retiring_ahb != nullptr) {
        AHardwareBuffer_release(ctx->retiring_ahb);
        ctx->retiring_ahb = nullptr;
    }
    if (ctx->bridge != nullptr) {
        if (ctx->ticket_id != 0ULL) {
            std::lock_guard<std::mutex> lock(ctx->bridge->mtx);
            if (ctx->bridge->alive) {
                CompletedScanoutItem item{};
                item.ticket_id = ctx->ticket_id;
                item.release_fence = std::move(owned_rel);
                ctx->bridge->completed.push_back(std::move(item));
                if (ctx->bridge->wakeup != nullptr) {
                    ctx->bridge->wakeup->notify();
                }
            }
        }
        ctx->bridge->release();
        ctx->bridge = nullptr;
    }
    delete ctx;
}

void VkRenderer::Impl::park_latched_for_retirement(ASurfaceTransaction* txn) noexcept {
    if (latched_node == nullptr) {
        return;
    }
    ScanoutHoldNode* prev = latched_node;
    latched_node = nullptr;

    if (txn != nullptr && sc_bridge != nullptr) {
        auto* ctx = new (std::nothrow) TxnCompleteCtx();
        if (ctx != nullptr) {
            const uint64_t tid = ++next_ticket_id;
            prev->ticket_id = tid;
            sc_bridge->retain();
            ctx->bridge = sc_bridge;
            ctx->retiring_ahb = prev->ahb;
            prev->ahb = nullptr;
            ctx->ticket_id = tid;
            retiring_nodes.push_back(prev);
            ASurfaceTransaction_setOnComplete(txn, ctx, on_sf_transaction_complete);
            return;
        }
    }

    if (prev->ahb != nullptr) {
        AHardwareBuffer_release(prev->ahb);
        prev->ahb = nullptr;
    }
    {
        std::lock_guard<std::mutex> pool_lock(pool_mtx);
        if (prev->ahb_slot_index < ahb_pool.size() &&
            ahb_pool[prev->ahb_slot_index].sf_refs > 0U) {
            --ahb_pool[prev->ahb_slot_index].sf_refs;
        }
    }
    prev->detach_listeners();
    delete prev;
}

void VkRenderer::Impl::retire_scanout_layer() noexcept {
    if (sc_layer != nullptr) {
        ASurfaceTransaction* txn = ASurfaceTransaction_create();
        if (txn != nullptr) {
            ASurfaceTransaction_setVisibility(
                txn, sc_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            ASurfaceTransaction_reparent(txn, sc_layer, nullptr);
            park_latched_for_retirement(txn);
            ASurfaceTransaction_apply(txn);
            ASurfaceTransaction_delete(txn);
        } else {
            park_latched_for_retirement(nullptr);
        }
        ASurfaceControl_release(sc_layer);
        sc_layer = nullptr;
    } else {
        park_latched_for_retirement(nullptr);
    }
    sc_visible = false;
    sc_geo_valid = false;
    sc_last_src_w = 0;
    sc_last_src_h = 0;
    sc_last_dst_w = 0;
    sc_last_dst_h = 0;
    sc_last_refresh_mhz = 0;
    sc_last_transform = ANATIVEWINDOW_TRANSFORM_IDENTITY;
    sc_last_dataspace = ADATASPACE_UNKNOWN;
}

bool VkRenderer::Impl::ensure_scanout_layer() noexcept {
    if (sc_layer != nullptr) {
        return true;
    }
    if (parent_sc != nullptr) {
        sc_layer = ASurfaceControl_create(parent_sc, "wc-zero-copy");
    } else if (current_window != nullptr) {
        sc_layer = ASurfaceControl_createFromWindow(current_window, "wc-zero-copy");
    }
    if (sc_layer == nullptr) {
        return false;
    }
    sc_visible = false;
    sc_geo_valid = false;
    sc_last_src_w = 0;
    sc_last_src_h = 0;
    sc_last_dst_w = 0;
    sc_last_dst_h = 0;
    sc_last_refresh_mhz = 0;
    sc_last_transform = ANATIVEWINDOW_TRANSFORM_IDENTITY;
    sc_last_dataspace = ADATASPACE_UNKNOWN;
    return true;
}
#endif  // __ANDROID__

wc_status_t VkRenderer::set_window(ANativeWindow* window,
                                   uint32_t width,
                                   uint32_t height) noexcept {
    bool inferred_hdr = false;
#ifdef __ANDROID__
    if (window != nullptr) {
        inferred_hdr =
            (ANativeWindow_getFormat(window) == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM);
    }
#endif
    return set_surface_control(nullptr, window, width, height, width, height, 0U, inferred_hdr);
}

wc_status_t VkRenderer::set_surface_control(ASurfaceControl* surface_control,
                                            ANativeWindow* window,
                                            uint32_t width,
                                            uint32_t height,
                                            uint32_t dst_width,
                                            uint32_t dst_height,
                                            uint32_t refresh_mhz,
                                            bool hdr_enabled) noexcept {
    vk_log("set_surface_control(sc=%p, win=%p, %ux%u -> %ux%u, hz=%u, hdr=%d)",
           static_cast<void*>(surface_control), static_cast<void*>(window),
           width, height, dst_width, dst_height, refresh_mhz, hdr_enabled ? 1 : 0);
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return (surface_control == nullptr && window == nullptr) ? WC_OK : WC_ERR_EGL;
    }

    impl_->discard_pending_vk_job();
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
#ifdef __ANDROID__
    impl_->retire_scanout_layer();
#endif
    impl_->destroy_vk_surface_and_swapchain();
    impl_->release_window_ref();
    impl_->parent_sc = nullptr;

    if (surface_control == nullptr && window == nullptr) {
        return WC_OK;
    }

#ifdef __ANDROID__
    if (window != nullptr) {
        ANativeWindow_acquire(window);
    }
#endif
    impl_->current_window = window;
    impl_->parent_sc = surface_control;
    if (width > 0U && height > 0U) {
        impl_->desired_width = width;
        impl_->desired_height = height;
    }
    impl_->dst_width = (dst_width > 0U) ? dst_width : impl_->desired_width;
    impl_->dst_height = (dst_height > 0U) ? dst_height : impl_->desired_height;
    if (refresh_mhz > 0U) {
        impl_->desired_refresh_mhz = refresh_mhz;
    }
    impl_->hdr_enabled = hdr_enabled;

#ifdef __ANDROID__
    __android_log_print(
        ANDROID_LOG_INFO, "wayland_core",
        "set_surface_control OK sc=%p win=%p buf=%ux%u dst=%ux%u hz=%u hdr=%d",
        static_cast<void*>(surface_control), static_cast<void*>(window),
        impl_->desired_width, impl_->desired_height,
        impl_->dst_width, impl_->dst_height,
        impl_->desired_refresh_mhz, hdr_enabled ? 1 : 0);
    return WC_OK;
#else
    return impl_->ensure_swapchain_ready() ? WC_OK : WC_ERR_EGL;
#endif
}

void VkRenderer::notify_output_resize(uint32_t width,
                                      uint32_t height,
                                      uint32_t refresh_mhz) noexcept {
    if (impl_ == nullptr || width == 0u || height == 0u) {
        return;
    }
    impl_->desired_width = width;
    impl_->desired_height = height;
    if (impl_->dst_width == 0U || impl_->dst_height == 0U) {
        impl_->dst_width = width;
        impl_->dst_height = height;
    }
    if (refresh_mhz > 0U) {
        impl_->desired_refresh_mhz = refresh_mhz;
    }
#ifdef __ANDROID__
    impl_->sc_geo_valid = false;
#endif
    if (impl_->swapchain != VK_NULL_HANDLE &&
        (impl_->swapchain_width != width || impl_->swapchain_height != height)) {
        impl_->swapchain_dirty = true;
    }
}

void VkRenderer::set_output_viewport(uint32_t dst_width,
                                     uint32_t dst_height) noexcept {
    if (impl_ == nullptr || dst_width == 0U || dst_height == 0U) {
        return;
    }
    impl_->dst_width = dst_width;
    impl_->dst_height = dst_height;
#ifdef __ANDROID__
    impl_->sc_geo_valid = false;
#endif
}

bool VkRenderer::try_direct_scanout(PendingCommit& commit) noexcept {
#ifdef __ANDROID__
    if (impl_ == nullptr || !commit.has_dmabuf) {
        return false;
    }
    if (impl_->parent_sc == nullptr && impl_->current_window == nullptr) {
        return false;
    }
    const DmabufDesc& buf = commit.dmabuf;
    vk_log("try_direct_scanout: uid=%llu %ux%u fmt=0x%x mod=0x%llx planes=%u off=%u stride=%u y_inv=%d",
           static_cast<unsigned long long>(buf.uid),
           buf.width, buf.height, buf.format,
           static_cast<unsigned long long>(buf.modifier),
           buf.num_planes, buf.planes[0].offset, buf.planes[0].stride,
           buf.y_invert ? 1 : 0);
    if (buf.num_planes != 1U || !buf.planes[0].fd.valid() ||
        buf.planes[0].offset != 0U ||
        buf.width == 0U || buf.height == 0U) {
        return false;
    }

    size_t slot_idx = SIZE_MAX;
    uint32_t slot_width = 0U;
    uint32_t slot_alloc_height = 0U;
    uint32_t slot_height = 0U;
    uint32_t slot_stride_bytes = 0U;
    uint32_t slot_ahb_format = 0U;
    AHardwareBuffer* slot_ahb = nullptr;
    {
        std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
        for (const auto& binding : impl_->uid_bindings) {
            if (binding.occupied && binding.uid == buf.uid &&
                binding.slot_index < impl_->ahb_pool.size() &&
                impl_->ahb_pool[binding.slot_index].occupied) {
                slot_idx = binding.slot_index;
                break;
            }
        }
        if (slot_idx == SIZE_MAX) {
            struct stat st{};
            if (::fstat(buf.planes[0].fd.get(), &st) != 0 ||
                !impl_->find_ahb_slot_by_stat(st, slot_idx)) {
                return false;
            }
        }
        auto& slot = impl_->ahb_pool[slot_idx];
        slot_width = slot.width;
        slot_alloc_height = slot.alloc_height;
        slot_height = slot.height;
        slot_stride_bytes = slot.stride_bytes;
        slot_ahb_format = slot.ahb_format;
        slot_ahb = slot.ahb;
    }

    if (slot_ahb == nullptr ||
        buf.width != slot_width ||
        buf.height == 0U ||
        buf.height > slot_alloc_height ||
        buf.planes[0].stride != slot_stride_bytes) {
        if ((impl_->vk_frames % 120U) == 0U) {
            __android_log_print(
                ANDROID_LOG_INFO, "wayland_core",
                "direct scanout miss uid=%llu: dmabuf(%ux%u stride=%u) vs AHB(%ux%u stride=%u) -> Vulkan fallback",
                static_cast<unsigned long long>(buf.uid),
                buf.width, buf.height, buf.planes[0].stride,
                slot_width, slot_height, slot_stride_bytes);
        }
        return false;
    }

    bool is_hdr10 = false;
    if (!is_direct_format_match(buf.format, slot_ahb_format, is_hdr10)) {
        if (!impl_->hdr_enabled) {
            if (buf.format == 0x34324241u || buf.format == 0x34324258u) {
                impl_->preferred_sdr_ahb_fmt = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            } else if (buf.format == 0x34325241u || buf.format == 0x34325258u) {
                impl_->preferred_sdr_ahb_fmt = kAhbFormatBgra8888;
            }
        }
        return false;
    }

    impl_->discard_pending_vk_job();
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);

    if (!impl_->ensure_scanout_layer()) {
        return false;
    }

    if (impl_->surface != VK_NULL_HANDLE || impl_->swapchain != VK_NULL_HANDLE) {
        impl_->destroy_vk_surface_and_swapchain();
    }

    auto* new_node = new (std::nothrow) ScanoutHoldNode();
    if (new_node == nullptr) {
        return false;
    }

    ASurfaceTransaction* txn = ASurfaceTransaction_create();
    if (txn == nullptr) {
        delete new_node;
        return false;
    }

    if (!impl_->sc_visible) {
        ASurfaceTransaction_setZOrder(txn, impl_->sc_layer, 1);
        ASurfaceTransaction_setVisibility(
            txn, impl_->sc_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        ASurfaceTransaction_setBufferTransparency(
            txn, impl_->sc_layer, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
        impl_->sc_visible = true;
    }

    const ADataSpace target_ds = is_hdr10 ? ADATASPACE_BT2020_PQ : ADATASPACE_SRGB;
    if (impl_->sc_last_dataspace != target_ds) {
        ASurfaceTransaction_setBufferDataSpace(txn, impl_->sc_layer, target_ds);
        impl_->sc_last_dataspace = target_ds;
    }

    const uint32_t target_dst_w = (impl_->dst_width > 0U) ? impl_->dst_width : buf.width;
    const uint32_t target_dst_h = (impl_->dst_height > 0U) ? impl_->dst_height : buf.height;
    const int32_t target_transform =
        buf.y_invert ? ANATIVEWINDOW_TRANSFORM_MIRROR_VERTICAL : ANATIVEWINDOW_TRANSFORM_IDENTITY;
    if (!impl_->sc_geo_valid ||
        impl_->sc_last_src_w != buf.width ||
        impl_->sc_last_src_h != buf.height ||
        impl_->sc_last_dst_w != target_dst_w ||
        impl_->sc_last_dst_h != target_dst_h ||
        impl_->sc_last_transform != target_transform) {
        ARect src_rect{0, 0, static_cast<int32_t>(buf.width), static_cast<int32_t>(buf.height)};
        ARect dst_rect{0, 0, static_cast<int32_t>(target_dst_w), static_cast<int32_t>(target_dst_h)};
        ASurfaceTransaction_setGeometry(
            txn, impl_->sc_layer, src_rect, dst_rect, target_transform);
        impl_->sc_geo_valid = true;
        impl_->sc_last_src_w = buf.width;
        impl_->sc_last_src_h = buf.height;
        impl_->sc_last_dst_w = target_dst_w;
        impl_->sc_last_dst_h = target_dst_h;
        impl_->sc_last_transform = target_transform;
    }

    if (impl_->desired_refresh_mhz > 0U &&
        impl_->sc_last_refresh_mhz != impl_->desired_refresh_mhz) {
        const float hz = static_cast<float>(impl_->desired_refresh_mhz) / 1000.0f;
        ASurfaceTransaction_setFrameRate(
            txn, impl_->sc_layer, hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
        impl_->sc_last_refresh_mhz = impl_->desired_refresh_mhz;
    }

    ARect dmg_rect{0, 0, static_cast<int32_t>(buf.width), static_cast<int32_t>(buf.height)};
    if (!commit.full_damage && commit.damage_w > 0 && commit.damage_h > 0) {
        const int32_t bw = static_cast<int32_t>(buf.width);
        const int32_t bh = static_cast<int32_t>(buf.height);
        const int32_t x0 = std::clamp(commit.damage_x, 0, bw);
        const int32_t y0 = std::clamp(commit.damage_y, 0, bh);
        const int32_t x1 = std::clamp(commit.damage_x + commit.damage_w, x0, bw);
        const int32_t y1 = std::clamp(commit.damage_y + commit.damage_h, y0, bh);
        if (x1 > x0 && y1 > y0) {
            dmg_rect = ARect{x0, y0, x1, y1};
        }
    }
    ASurfaceTransaction_setDamageRegion(txn, impl_->sc_layer, &dmg_rect, 1U);

    int acquire_fd = commit.acquire_fence.valid() ? commit.acquire_fence.release() : -1;
    if (acquire_fd < 0 && buf.planes[0].fd.valid()) {
        acquire_fd = export_dmabuf_read_sync_file(buf.planes[0].fd.get()).release();
    }
    ASurfaceTransaction_setBuffer(txn, impl_->sc_layer, slot_ahb, acquire_fd);

    impl_->park_latched_for_retirement(txn);

    AHardwareBuffer_acquire(slot_ahb);
    {
        std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
        if (slot_idx < impl_->ahb_pool.size() && impl_->ahb_pool[slot_idx].occupied) {
            impl_->ahb_pool[slot_idx].sf_refs += 1U;
            impl_->ahb_pool[slot_idx].last_used = ++impl_->use_counter;
        }
    }

    new_node->buffer_uid = commit.buffer_uid;
    new_node->ahb_slot_index = slot_idx;
    new_node->ahb = slot_ahb;
    new_node->attach_resources(commit.buffer_res, commit.release_res);
    commit.buffer_res = nullptr;
    commit.release_res = nullptr;
    impl_->latched_node = new_node;

    ASurfaceTransaction_apply(txn);
    ASurfaceTransaction_delete(txn);

    if ((impl_->sc_frames++ % 120U) == 0U) {
        vk_log("sc direct zero-copy present pool[%zu] %ux%u->%ux%u hdr=%d",
               slot_idx, buf.width, buf.height, target_dst_w, target_dst_h, is_hdr10 ? 1 : 0);
        __android_log_print(
            ANDROID_LOG_INFO, "wayland_core",
            "sc ZERO-COPY scanout pool[%zu] (%ux%u -> %ux%u stride=%u hdr=%d)",
            slot_idx, buf.width, buf.height, target_dst_w, target_dst_h,
            slot_stride_bytes, is_hdr10 ? 1 : 0);
    }
    return true;
#else
    (void)commit;
    return false;
#endif
}

void VkRenderer::drain_scanout_releases(ExplicitSyncManager* sync_mgr) noexcept {
    if (impl_ == nullptr || impl_->sc_bridge == nullptr) {
        return;
    }
    std::vector<CompletedScanoutItem> batch{};
    {
        std::lock_guard<std::mutex> lock(impl_->sc_bridge->mtx);
        if (impl_->sc_bridge->completed.empty()) {
            return;
        }
        batch.swap(impl_->sc_bridge->completed);
    }

    for (auto& item : batch) {
        ScanoutHoldNode* matched = nullptr;
        for (auto it = impl_->retiring_nodes.begin(); it != impl_->retiring_nodes.end(); ++it) {
            if (*it != nullptr && (*it)->ticket_id == item.ticket_id) {
                matched = *it;
                impl_->retiring_nodes.erase(it);
                break;
            }
        }
        if (matched == nullptr) {
            continue;
        }
#ifdef __ANDROID__
        if (matched->ahb != nullptr) {
            AHardwareBuffer_release(matched->ahb);
            matched->ahb = nullptr;
        }
        if (matched->ahb_slot_index < impl_->ahb_pool.size()) {
            std::lock_guard<std::mutex> pool_lock(impl_->pool_mtx);
            auto& slot = impl_->ahb_pool[matched->ahb_slot_index];
            if (slot.sf_refs > 0U) {
                --slot.sf_refs;
            }
            if (slot.occupied && slot.sf_refs == 0U &&
                slot.wl_refs == 0U && slot.had_wl_binding) {
                impl_->destroy_ahb_slot(slot);
            }
        }
#endif

        wl_resource* buf_res = matched->buffer_res;
        wl_resource* rel_res = matched->release_res;
        matched->detach_listeners();
        delete matched;

        if (sync_mgr != nullptr) {
            sync_mgr->complete_buffer_release(buf_res, rel_res, std::move(item.release_fence));
        }
    }
}

}  // namespace wc

#endif  // WC_ENABLE_VULKAN
