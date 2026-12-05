#include "../core/core_state.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <string>
#include <unistd.h>
#include <vector>

namespace wc {

namespace {

constexpr size_t kMaxClipboardBytes = 4U * 1024U * 1024U;
constexpr const char* kMimeUtf8 = "text/plain;charset=utf-8";
constexpr const char* kMimePlain = "text/plain";
constexpr const char* kMimeUtf8String = "UTF8_STRING";

void set_fd_nonblock_cloexec(int fd) noexcept {
    if (fd < 0) {
        return;
    }
    int f = ::fcntl(fd, F_GETFD, 0);
    if (f >= 0) {
        (void)::fcntl(fd, F_SETFD, f | FD_CLOEXEC);
    }
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
}

bool is_supported_text_mime(const char* mime) noexcept {
    if (mime == nullptr) {
        return false;
    }
    return std::strcmp(mime, kMimeUtf8) == 0 ||
           std::strcmp(mime, kMimePlain) == 0 ||
           std::strcmp(mime, kMimeUtf8String) == 0;
}

struct ClientDataSource {
    wl_resource* resource{nullptr};
    std::vector<std::string> mime_types{};
};

}  // namespace

struct DataDeviceManager::Impl {
    struct AsyncWriteJob {
        Impl* owner{nullptr};
        UniqueFd fd{};
        wl_event_source* source{nullptr};
        std::string payload{};
        size_t offset{0};
    };

    struct AsyncReadJob {
        Impl* owner{nullptr};
        UniqueFd fd{};
        wl_event_source* source{nullptr};
        std::string buffer{};
    };

    wl_display* display{nullptr};
    wl_event_loop* loop{nullptr};
    wc_core* core{nullptr};
    wl_global* manager_global{nullptr};

    std::vector<wl_resource*> devices{};
    std::vector<ClientDataSource*> client_sources{};
    std::vector<AsyncWriteJob*> write_jobs{};
    AsyncReadJob* active_read{nullptr};

    std::string host_clipboard{};
    bool has_host_clipboard{false};

    void cancel_active_read() noexcept {
        if (active_read == nullptr) {
            return;
        }
        if (active_read->source != nullptr) {
            wl_event_source_remove(active_read->source);
            active_read->source = nullptr;
        }
        delete active_read;
        active_read = nullptr;
    }

    void cancel_all_writes() noexcept {
        for (AsyncWriteJob* job : write_jobs) {
            if (job->source != nullptr) {
                wl_event_source_remove(job->source);
                job->source = nullptr;
            }
            delete job;
        }
        write_jobs.clear();
    }

    void finish_write_job(AsyncWriteJob* job) noexcept {
        if (job == nullptr) {
            return;
        }
        if (job->source != nullptr) {
            wl_event_source_remove(job->source);
            job->source = nullptr;
        }
        auto it = std::remove(write_jobs.begin(), write_jobs.end(), job);
        write_jobs.erase(it, write_jobs.end());
        delete job;
    }

    static int on_write_ready(int fd, uint32_t mask, void* data) noexcept {
        auto* job = static_cast<AsyncWriteJob*>(data);
        if (job == nullptr || job->owner == nullptr) {
            return 0;
        }
        if ((mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) != 0U) {
            job->owner->finish_write_job(job);
            return 0;
        }
        while (job->offset < job->payload.size()) {
            const size_t remaining = job->payload.size() - job->offset;
            ssize_t n = ::write(fd, job->payload.data() + job->offset, remaining);
            if (n > 0) {
                job->offset += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return 0;
            }
            job->owner->finish_write_job(job);
            return 0;
        }
        job->owner->finish_write_job(job);
        return 0;
    }

    static int on_read_ready(int fd, uint32_t mask, void* data) noexcept {
        auto* job = static_cast<AsyncReadJob*>(data);
        if (job == nullptr || job->owner == nullptr) {
            return 0;
        }
        Impl* self = job->owner;
        char chunk[4096];
        bool eof = false;
        while (true) {
            ssize_t n = ::read(fd, chunk, sizeof(chunk));
            if (n > 0) {
                const size_t count = static_cast<size_t>(n);
                if (job->buffer.size() + count <= kMaxClipboardBytes) {
                    job->buffer.append(chunk, count);
                } else {
                    const size_t room = kMaxClipboardBytes - job->buffer.size();
                    if (room > 0U) {
                        job->buffer.append(chunk, room);
                    }
                    eof = true;
                    break;
                }
                continue;
            }
            if (n == 0) {
                eof = true;
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            eof = true;
            break;
        }

        if (eof || (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) != 0U) {
            std::string result = std::move(job->buffer);
            self->cancel_active_read();
            if (self->core != nullptr &&
                self->core->config.callbacks.on_clipboard_text != nullptr) {
                self->core->config.callbacks.on_clipboard_text(
                    self->core->config.userdata, result.data(), result.size());
            }
        }
        return 0;
    }

    void offer_host_selection_to(wl_resource* device) noexcept {
        if (device == nullptr || !has_host_clipboard) {
            return;
        }
        wl_client* client = wl_resource_get_client(device);
        const int ver = wl_resource_get_version(device);
        wl_resource* offer = wl_resource_create(
            client, &wl_data_offer_interface, ver, 0);
        if (offer == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(offer, &kDataOfferInterface, this, nullptr);
        wl_data_device_send_data_offer(device, offer);
        wl_data_offer_send_offer(offer, kMimeUtf8);
        wl_data_offer_send_offer(offer, kMimePlain);
        wl_data_offer_send_offer(offer, kMimeUtf8String);
        wl_data_device_send_selection(device, offer);
    }

    void broadcast_host_clipboard() noexcept {
        for (wl_resource* dev : devices) {
            offer_host_selection_to(dev);
        }
    }

    void read_from_client_source(ClientDataSource* src) noexcept {
        if (src == nullptr || src->resource == nullptr || loop == nullptr) {
            return;
        }
        const char* chosen_mime = nullptr;
        for (const std::string& m : src->mime_types) {
            if (m == kMimeUtf8) {
                chosen_mime = kMimeUtf8;
                break;
            }
            if (chosen_mime == nullptr && (m == kMimePlain || m == kMimeUtf8String)) {
                chosen_mime = m.c_str();
            }
        }
        if (chosen_mime == nullptr) {
            return;
        }

        int pipe_fds[2] = {-1, -1};
        if (::pipe2(pipe_fds, O_NONBLOCK | O_CLOEXEC) != 0) {
            return;
        }
        UniqueFd read_fd(pipe_fds[0]);
        UniqueFd write_fd(pipe_fds[1]);

        cancel_active_read();
        auto* job = new (std::nothrow) AsyncReadJob();
        if (job == nullptr) {
            return;
        }
        job->owner = this;
        job->fd = std::move(read_fd);
        job->source = wl_event_loop_add_fd(
            loop, job->fd.get(), WL_EVENT_READABLE, on_read_ready, job);
        if (job->source == nullptr) {
            delete job;
            return;
        }
        active_read = job;
        wl_data_source_send_send(src->resource, chosen_mime, write_fd.get());
        /* Close write end on our side so client EOF reaches read_fd cleanly. */
    }

    /* ---- wl_data_offer ---- */

    static void offer_accept(wl_client* /*client*/,
                             wl_resource* /*resource*/,
                             uint32_t /*serial*/,
                             const char* /*mime_type*/) noexcept {}

    static void offer_receive(wl_client* /*client*/,
                              wl_resource* resource,
                              const char* mime_type,
                              int32_t raw_fd) noexcept {
        UniqueFd fd(raw_fd);
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr || !fd.valid() || !is_supported_text_mime(mime_type) ||
            self->loop == nullptr) {
            return;
        }
        set_fd_nonblock_cloexec(fd.get());

        auto* job = new (std::nothrow) AsyncWriteJob();
        if (job == nullptr) {
            return;
        }
        job->owner = self;
        job->fd = std::move(fd);
        job->payload = self->host_clipboard;
        job->offset = 0;

        /* Fast non-blocking initial write; register WRITABLE only if remainder exists. */
        while (job->offset < job->payload.size()) {
            ssize_t n = ::write(job->fd.get(),
                                job->payload.data() + job->offset,
                                job->payload.size() - job->offset);
            if (n > 0) {
                job->offset += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                job->source = wl_event_loop_add_fd(
                    self->loop, job->fd.get(), WL_EVENT_WRITABLE, on_write_ready, job);
                if (job->source != nullptr) {
                    self->write_jobs.push_back(job);
                    return;
                }
            }
            break;
        }
        delete job;
    }

    static void offer_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void offer_finish(wl_client* /*client*/, wl_resource* /*resource*/) noexcept {}

    static void offer_set_actions(wl_client* /*client*/,
                                  wl_resource* /*resource*/,
                                  uint32_t /*dnd_actions*/,
                                  uint32_t /*preferred_action*/) noexcept {}

    /* ---- wl_data_source ---- */

    static void on_source_destroy(wl_resource* resource) noexcept {
        auto* src = static_cast<ClientDataSource*>(wl_resource_get_user_data(resource));
        if (src == nullptr) {
            return;
        }
        src->resource = nullptr;
        delete src;
    }

    static void source_offer(wl_client* /*client*/,
                             wl_resource* resource,
                             const char* mime_type) noexcept {
        auto* src = static_cast<ClientDataSource*>(wl_resource_get_user_data(resource));
        if (src != nullptr && mime_type != nullptr && src->mime_types.size() < 64U) {
            src->mime_types.emplace_back(mime_type);
        }
    }

    static void source_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void source_set_actions(wl_client* /*client*/,
                                   wl_resource* /*resource*/,
                                   uint32_t /*dnd_actions*/) noexcept {}

    /* ---- wl_data_device ---- */

    static void on_device_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self != nullptr) {
            auto it = std::remove(self->devices.begin(), self->devices.end(), resource);
            self->devices.erase(it, self->devices.end());
        }
    }

    static void device_start_drag(wl_client* /*client*/,
                                  wl_resource* /*resource*/,
                                  wl_resource* /*source*/,
                                  wl_resource* /*origin*/,
                                  wl_resource* /*icon*/,
                                  uint32_t /*serial*/) noexcept {}

    static void device_set_selection(wl_client* /*client*/,
                                     wl_resource* resource,
                                     wl_resource* source,
                                     uint32_t /*serial*/) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr || source == nullptr) {
            return;
        }
        auto* src = static_cast<ClientDataSource*>(wl_resource_get_user_data(source));
        if (src != nullptr) {
            self->read_from_client_source(src);
        }
    }

    static void device_release(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    /* ---- wl_data_device_manager ---- */

    static void mgr_create_data_source(wl_client* client,
                                       wl_resource* resource,
                                       uint32_t id) noexcept {
        wl_resource* src_res = wl_resource_create(
            client, &wl_data_source_interface, wl_resource_get_version(resource), id);
        if (src_res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        auto* src = new (std::nothrow) ClientDataSource();
        if (src == nullptr) {
            wl_resource_destroy(src_res);
            wl_client_post_no_memory(client);
            return;
        }
        src->resource = src_res;
        wl_resource_set_implementation(
            src_res, &kDataSourceInterface, src, on_source_destroy);
    }

    static void mgr_get_data_device(wl_client* client,
                                    wl_resource* resource,
                                    uint32_t id,
                                    wl_resource* /*seat*/) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        wl_resource* dev = wl_resource_create(
            client, &wl_data_device_interface, wl_resource_get_version(resource), id);
        if (dev == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(
            dev, &kDataDeviceInterface, self, on_device_destroy);
        if (self != nullptr) {
            self->devices.push_back(dev);
            if (self->has_host_clipboard) {
                self->offer_host_selection_to(dev);
            }
        }
    }

    static void bind_manager(wl_client* client,
                             void* data,
                             uint32_t version,
                             uint32_t id) noexcept {
        const uint32_t bound_version = version < 3U ? version : 3U;
        wl_resource* res = wl_resource_create(
            client, &wl_data_device_manager_interface,
            static_cast<int>(bound_version), id);
        if (res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(res, &kManagerInterface, data, nullptr);
    }

    static const struct wl_data_offer_interface kDataOfferInterface;
    static const struct wl_data_source_interface kDataSourceInterface;
    static const struct wl_data_device_interface kDataDeviceInterface;
    static const struct wl_data_device_manager_interface kManagerInterface;
};

const struct wl_data_offer_interface DataDeviceManager::Impl::kDataOfferInterface = {
    DataDeviceManager::Impl::offer_accept,
    DataDeviceManager::Impl::offer_receive,
    DataDeviceManager::Impl::offer_destroy,
    DataDeviceManager::Impl::offer_finish,
    DataDeviceManager::Impl::offer_set_actions,
};

const struct wl_data_source_interface DataDeviceManager::Impl::kDataSourceInterface = {
    DataDeviceManager::Impl::source_offer,
    DataDeviceManager::Impl::source_destroy,
    DataDeviceManager::Impl::source_set_actions,
};

const struct wl_data_device_interface DataDeviceManager::Impl::kDataDeviceInterface = {
    DataDeviceManager::Impl::device_start_drag,
    DataDeviceManager::Impl::device_set_selection,
    DataDeviceManager::Impl::device_release,
};

const struct wl_data_device_manager_interface DataDeviceManager::Impl::kManagerInterface = {
    DataDeviceManager::Impl::mgr_create_data_source,
    DataDeviceManager::Impl::mgr_get_data_device,
};

DataDeviceManager::~DataDeviceManager() noexcept {
    if (impl_ != nullptr) {
        impl_->cancel_active_read();
        impl_->cancel_all_writes();
        if (impl_->manager_global != nullptr) {
            wl_global_destroy(impl_->manager_global);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool DataDeviceManager::init(wl_display* display,
                             wl_event_loop* loop,
                             wc_core* core) noexcept {
    if (display == nullptr || loop == nullptr || core == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->loop = loop;
    impl->core = core;
    impl->manager_global = wl_global_create(
        display, &wl_data_device_manager_interface, 3, impl, Impl::bind_manager);
    if (impl->manager_global == nullptr) {
        delete impl;
        return false;
    }
    impl_ = impl;
    return true;
}

void DataDeviceManager::set_host_clipboard(std::string utf8) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->host_clipboard = std::move(utf8);
    impl_->has_host_clipboard = true;
    impl_->broadcast_host_clipboard();
}

void DataDeviceManager::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->cancel_active_read();
    impl_->cancel_all_writes();
    impl_->devices.clear();
}

}  // namespace wc
