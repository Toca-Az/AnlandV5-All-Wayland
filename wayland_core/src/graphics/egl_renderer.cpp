#include "../core/core_state.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>

#ifdef __ANDROID__
#include <android/native_window.h>
#include <android/log.h>
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

#ifndef EGL_LINUX_DMA_BUF_EXT
#define EGL_LINUX_DMA_BUF_EXT 0x3270
#endif
#ifndef EGL_LINUX_DRM_FOURCC_EXT
#define EGL_LINUX_DRM_FOURCC_EXT 0x3271
#endif
#ifndef EGL_DMA_BUF_PLANE0_FD_EXT
#define EGL_DMA_BUF_PLANE0_FD_EXT 0x3272
#endif
#ifndef EGL_DMA_BUF_PLANE0_OFFSET_EXT
#define EGL_DMA_BUF_PLANE0_OFFSET_EXT 0x3273
#endif
#ifndef EGL_DMA_BUF_PLANE0_PITCH_EXT
#define EGL_DMA_BUF_PLANE0_PITCH_EXT 0x3274
#endif
#ifndef EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT
#define EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT 0x3443
#endif
#ifndef EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT
#define EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT 0x3444
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif
#ifndef EGL_NO_NATIVE_FENCE_FD_ANDROID
#define EGL_NO_NATIVE_FENCE_FD_ANDROID (-1)
#endif

namespace wc {

namespace {

constexpr size_t kImageCacheCapacity = 32;

struct ImageCacheEntry {
    uint64_t uid{0};
    uint64_t last_used{0};
    EGLImageKHR image{EGL_NO_IMAGE_KHR};
    bool occupied{false};
};

const char kVertexShaderSrc[] =
    "#version 300 es\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "  vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0,\n"
    "                  (gl_VertexID == 2) ? 3.0 : -1.0);\n"
    "  v_uv = pos * 0.5 + 0.5;\n"
    "  gl_Position = vec4(pos, 0.0, 1.0);\n"
    "}\n";

const char kFragmentShaderSrc[] =
    "#version 300 es\n"
    "#extension GL_OES_EGL_image_external_essl3 : require\n"
    "precision mediump float;\n"
    "in vec2 v_uv;\n"
    "uniform samplerExternalOES u_tex;\n"
    "out vec4 frag_color;\n"
    "void main() {\n"
    "  frag_color = texture(u_tex, vec2(v_uv.x, 1.0 - v_uv.y));\n"
    "}\n";

GLuint compile_shader(GLenum type, const char* src) noexcept {
    GLuint shader = glCreateShader(type);
    if (shader == 0) {
        return 0;
    }
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok == 0) {
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

}  // namespace

struct EglRenderer::Impl {
    EGLDisplay display{EGL_NO_DISPLAY};
    EGLConfig config{nullptr};
    EGLContext context{EGL_NO_CONTEXT};
    EGLSurface surface{EGL_NO_SURFACE};

    uint32_t surface_width{0};
    uint32_t surface_height{0};

    GLuint program{0};
    GLuint vao{0};
    GLuint texture{0};

    PFNEGLCREATEIMAGEKHRPROC create_image{nullptr};
    PFNEGLDESTROYIMAGEKHRPROC destroy_image{nullptr};
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_texture{nullptr};
    PFNEGLCREATESYNCKHRPROC create_sync{nullptr};
    PFNEGLDESTROYSYNCKHRPROC destroy_sync{nullptr};
    PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_native_fence_fd{nullptr};
    PFNEGLQUERYDMABUFFORMATSEXTPROC query_dmabuf_formats{nullptr};
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_dmabuf_modifiers{nullptr};

    std::array<ImageCacheEntry, kImageCacheCapacity> cache{};
    uint64_t use_counter{0};

    void destroy_gl_objects() noexcept {
        if (texture != 0) {
            glDeleteTextures(1, &texture);
            texture = 0;
        }
        if (vao != 0) {
            glDeleteVertexArrays(1, &vao);
            vao = 0;
        }
        if (program != 0) {
            glDeleteProgram(program);
            program = 0;
        }
    }

    bool init_gl_objects() noexcept {
        if (program != 0) {
            return true;
        }
        GLuint vs = compile_shader(GL_VERTEX_SHADER, kVertexShaderSrc);
        GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFragmentShaderSrc);
        if (vs == 0 || fs == 0) {
            if (vs != 0) glDeleteShader(vs);
            if (fs != 0) glDeleteShader(fs);
            return false;
        }
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        glDeleteShader(vs);
        glDeleteShader(fs);

        GLint linked = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (linked == 0) {
            glDeleteProgram(program);
            program = 0;
            return false;
        }
        glGenVertexArrays(1, &vao);
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        return true;
    }

    EGLImageKHR get_or_import_image(const DmabufDesc& buf) noexcept {
        if (display == EGL_NO_DISPLAY || create_image == nullptr) {
            return EGL_NO_IMAGE_KHR;
        }
        for (auto& entry : cache) {
            if (entry.occupied && entry.uid == buf.uid) {
                entry.last_used = ++use_counter;
                return entry.image;
            }
        }
        if (buf.num_planes == 0 || !buf.planes[0].fd.valid()) {
            return EGL_NO_IMAGE_KHR;
        }

        EGLint attrs[48];
        size_t idx = 0;
        attrs[idx++] = EGL_WIDTH;
        attrs[idx++] = static_cast<EGLint>(buf.width);
        attrs[idx++] = EGL_HEIGHT;
        attrs[idx++] = static_cast<EGLint>(buf.height);
        attrs[idx++] = EGL_LINUX_DRM_FOURCC_EXT;
        attrs[idx++] = static_cast<EGLint>(buf.format);

        attrs[idx++] = EGL_DMA_BUF_PLANE0_FD_EXT;
        attrs[idx++] = buf.planes[0].fd.get();
        attrs[idx++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
        attrs[idx++] = static_cast<EGLint>(buf.planes[0].offset);
        attrs[idx++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
        attrs[idx++] = static_cast<EGLint>(buf.planes[0].stride);
        size_t no_mod_idx = idx;
        if (buf.modifier != 0x00ffffffffffffffULL) {
            attrs[idx++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            attrs[idx++] = static_cast<EGLint>(buf.modifier & 0xFFFFFFFFu);
            attrs[idx++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            attrs[idx++] = static_cast<EGLint>(buf.modifier >> 32);
        }
        attrs[idx++] = EGL_NONE;

        EGLImageKHR img = create_image(
            display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        if (img == EGL_NO_IMAGE_KHR && idx != no_mod_idx + 1) {
            attrs[no_mod_idx] = EGL_NONE;
            img = create_image(
                display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        }
        if (img == EGL_NO_IMAGE_KHR && buf.format == 0x34324241u) {
            attrs[5] = static_cast<EGLint>(0x34325241u);
            img = create_image(
                display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attrs);
        }
        if (img == EGL_NO_IMAGE_KHR) {
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                                "create_image failed: err=0x%x fmt=0x%x %ux%u stride=%u mod=0x%llx fd=%d",
                                eglGetError(), buf.format, buf.width, buf.height,
                                buf.planes[0].stride,
                                static_cast<unsigned long long>(buf.modifier),
                                buf.planes[0].fd.get());
#endif
            return EGL_NO_IMAGE_KHR;
        }

        ImageCacheEntry* victim = &cache[0];
        for (auto& entry : cache) {
            if (!entry.occupied) {
                victim = &entry;
                break;
            }
            if (entry.last_used < victim->last_used) {
                victim = &entry;
            }
        }
        if (victim->occupied && victim->image != EGL_NO_IMAGE_KHR &&
            destroy_image != nullptr) {
            destroy_image(display, victim->image);
        }
        victim->uid = buf.uid;
        victim->last_used = ++use_counter;
        victim->image = img;
        victim->occupied = true;
        return img;
    }
};

EglRenderer::~EglRenderer() noexcept {
    if (impl_ != nullptr) {
        purge_all_images();
        if (impl_->display != EGL_NO_DISPLAY) {
            if (impl_->surface != EGL_NO_SURFACE) {
                eglMakeCurrent(impl_->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                               EGL_NO_CONTEXT);
                impl_->destroy_gl_objects();
                eglDestroySurface(impl_->display, impl_->surface);
                impl_->surface = EGL_NO_SURFACE;
            }
            if (impl_->context != EGL_NO_CONTEXT) {
                eglDestroyContext(impl_->display, impl_->context);
                impl_->context = EGL_NO_CONTEXT;
            }
            eglTerminate(impl_->display);
            impl_->display = EGL_NO_DISPLAY;
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool EglRenderer::init_display() noexcept {
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (impl->display == EGL_NO_DISPLAY) {
        delete impl;
        return false;
    }
    if (eglInitialize(impl->display, nullptr, nullptr) == EGL_FALSE) {
        delete impl;
        return false;
    }

    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLint num_cfg = 0;
    if (eglChooseConfig(impl->display, cfg_attrs, &impl->config, 1, &num_cfg) == EGL_FALSE ||
        num_cfg < 1) {
        eglTerminate(impl->display);
        delete impl;
        return false;
    }

    const EGLint ctx_attrs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE,
    };
    impl->context = eglCreateContext(impl->display, impl->config,
                                     EGL_NO_CONTEXT, ctx_attrs);
    if (impl->context == EGL_NO_CONTEXT) {
        eglTerminate(impl->display);
        delete impl;
        return false;
    }

    impl->create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
        eglGetProcAddress("eglCreateImageKHR"));
    impl->destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
        eglGetProcAddress("eglDestroyImageKHR"));
    impl->image_target_texture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    impl->create_sync = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
        eglGetProcAddress("eglCreateSyncKHR"));
    impl->destroy_sync = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
        eglGetProcAddress("eglDestroySyncKHR"));
    impl->dup_native_fence_fd = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
        eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    impl->query_dmabuf_formats = reinterpret_cast<PFNEGLQUERYDMABUFFORMATSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufFormatsEXT"));
    impl->query_dmabuf_modifiers = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufModifiersEXT"));

    impl_ = impl;
    return true;
}

bool EglRenderer::is_ready() const noexcept {
    return impl_ != nullptr && impl_->display != EGL_NO_DISPLAY;
}

bool EglRenderer::has_window() const noexcept {
    return impl_ != nullptr && impl_->surface != EGL_NO_SURFACE;
}

void EglRenderer::bind_wakeup(WakeupEventFd* /*wakeup*/) noexcept {}

void EglRenderer::configure_target(uint32_t width,
                                   uint32_t height,
                                   uint32_t /*refresh_mhz*/,
                                   bool /*hdr_enabled*/) noexcept {
    if (impl_ != nullptr) {
        impl_->surface_width = width;
        impl_->surface_height = height;
    }
}

bool EglRenderer::can_export_dmabuf() const noexcept {
    return false;
}

bool EglRenderer::export_shared_dmabuf(uint64_t /*min_bytes*/,
                                       UniqueFd& out_fd,
                                       uint64_t& out_actual_bytes) noexcept {
    out_fd.reset();
    out_actual_bytes = 0;
    return false;
}

void EglRenderer::notify_output_resize(uint32_t width,
                                       uint32_t height,
                                       uint32_t /*refresh_mhz*/) noexcept {
    if (impl_ != nullptr) {
        impl_->surface_width = width;
        impl_->surface_height = height;
    }
}

void EglRenderer::register_dmabuf_uid(uint64_t /*uid*/, int /*dmabuf_fd*/) noexcept {}

bool EglRenderer::try_direct_scanout(PendingCommit& /*commit*/) noexcept {
    return false;
}

void EglRenderer::drain_scanout_releases(ExplicitSyncManager* /*sync_mgr*/) noexcept {}

std::vector<FormatModifier> EglRenderer::query_dmabuf_formats() const noexcept {
    std::vector<FormatModifier> out;
    if (impl_ == nullptr || impl_->display == EGL_NO_DISPLAY ||
        impl_->query_dmabuf_formats == nullptr) {
        out.push_back(FormatModifier{0x34324241u, 0});  // ABGR8888 LINEAR
        out.push_back(FormatModifier{0x34324258u, 0});  // XBGR8888 LINEAR
        return out;
    }
    EGLint count = 0;
    if (impl_->query_dmabuf_formats(impl_->display, 0, nullptr, &count) == EGL_FALSE ||
        count <= 0) {
        out.push_back(FormatModifier{0x34324241u, 0});  // ABGR8888 LINEAR
        out.push_back(FormatModifier{0x34324258u, 0});  // XBGR8888 LINEAR
        return out;
    }
    std::vector<EGLint> fmts(static_cast<size_t>(count));
    if (impl_->query_dmabuf_formats(impl_->display, count, fmts.data(), &count) == EGL_TRUE) {
        for (EGLint f : fmts) {
            out.push_back(FormatModifier{static_cast<uint32_t>(f), 0});
        }
    }
    return out;
}

wc_status_t EglRenderer::set_window(ANativeWindow* window,
                                    uint32_t width,
                                    uint32_t height) noexcept {
    if (impl_ == nullptr || impl_->display == EGL_NO_DISPLAY) {
        return window == nullptr ? WC_OK : WC_ERR_EGL;
    }
    if (impl_->surface != EGL_NO_SURFACE) {
        eglMakeCurrent(impl_->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        impl_->destroy_gl_objects();
        eglDestroySurface(impl_->display, impl_->surface);
        impl_->surface = EGL_NO_SURFACE;
    }
    if (window == nullptr) {
        return WC_OK;
    }
    impl_->surface = eglCreateWindowSurface(
        impl_->display,
        impl_->config,
        reinterpret_cast<EGLNativeWindowType>(window),
        nullptr);
    if (impl_->surface == EGL_NO_SURFACE) {
        return WC_ERR_EGL;
    }
    if (eglMakeCurrent(impl_->display, impl_->surface, impl_->surface,
                       impl_->context) == EGL_FALSE) {
        eglDestroySurface(impl_->display, impl_->surface);
        impl_->surface = EGL_NO_SURFACE;
        return WC_ERR_EGL;
    }
    impl_->surface_width = width;
    impl_->surface_height = height;
    if (!impl_->init_gl_objects()) {
        return WC_ERR_EGL;
    }
    return WC_OK;
}

wc_status_t EglRenderer::set_surface_control(ASurfaceControl* /*surface_control*/,
                                             ANativeWindow* window,
                                             uint32_t width,
                                             uint32_t height,
                                             uint32_t /*dst_width*/,
                                             uint32_t /*dst_height*/,
                                             uint32_t /*refresh_mhz*/,
                                             bool /*hdr_enabled*/) noexcept {
    return set_window(window, width, height);
}

bool EglRenderer::render_frame(const DmabufDesc& buf,
                               int32_t /*damage_x*/,
                               int32_t /*damage_y*/,
                               int32_t /*damage_w*/,
                               int32_t /*damage_h*/,
                               bool /*full_damage*/,
                               UniqueFd& out_release_fence) noexcept {
    out_release_fence.reset();
    if (impl_ == nullptr || impl_->display == EGL_NO_DISPLAY ||
        impl_->surface == EGL_NO_SURFACE) {
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_WARN, "wayland_core", "render: no display/surface (%p, %p)",
                            impl_ ? impl_->display : nullptr, impl_ ? impl_->surface : nullptr);
#endif
        return false;
    }
    EGLImageKHR img = impl_->get_or_import_image(buf);
    if (img == EGL_NO_IMAGE_KHR || impl_->image_target_texture == nullptr) {
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_WARN, "wayland_core", "render: import_image failed (img=%p, fn=%p)",
                            img, reinterpret_cast<void*>(impl_->image_target_texture));
#endif
        return false;
    }

    glViewport(0, 0,
               static_cast<GLsizei>(impl_->surface_width),
               static_cast<GLsizei>(impl_->surface_height));
    glUseProgram(impl_->program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, impl_->texture);
    impl_->image_target_texture(GL_TEXTURE_EXTERNAL_OES, img);
    glBindVertexArray(impl_->vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    if (impl_->create_sync != nullptr && impl_->dup_native_fence_fd != nullptr &&
        impl_->destroy_sync != nullptr) {
        EGLSyncKHR sync = impl_->create_sync(
            impl_->display, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
        if (sync != EGL_NO_SYNC_KHR) {
            glFlush();
            int fd = impl_->dup_native_fence_fd(impl_->display, sync);
            if (fd >= 0 && fd != EGL_NO_NATIVE_FENCE_FD_ANDROID) {
                out_release_fence.reset(fd);
            }
            impl_->destroy_sync(impl_->display, sync);
        }
    }

    return eglSwapBuffers(impl_->display, impl_->surface) == EGL_TRUE;
}

bool EglRenderer::render_shm_frame(const uint8_t* /*data*/,
                                   uint32_t /*width*/,
                                   uint32_t /*height*/,
                                   uint32_t /*stride*/,
                                   uint32_t /*format*/) noexcept {
    return false;
}

void EglRenderer::purge_buffer_uid(uint64_t uid) noexcept {
    if (impl_ == nullptr || impl_->display == EGL_NO_DISPLAY) {
        return;
    }
    for (auto& entry : impl_->cache) {
        if (entry.occupied && entry.uid == uid) {
            if (entry.image != EGL_NO_IMAGE_KHR && impl_->destroy_image != nullptr) {
                impl_->destroy_image(impl_->display, entry.image);
            }
            entry.image = EGL_NO_IMAGE_KHR;
            entry.occupied = false;
            entry.uid = 0;
        }
    }
}

void EglRenderer::purge_all_images() noexcept {
    if (impl_ == nullptr || impl_->display == EGL_NO_DISPLAY) {
        return;
    }
    for (auto& entry : impl_->cache) {
        if (entry.occupied && entry.image != EGL_NO_IMAGE_KHR &&
            impl_->destroy_image != nullptr) {
            impl_->destroy_image(impl_->display, entry.image);
        }
        entry.image = EGL_NO_IMAGE_KHR;
        entry.occupied = false;
        entry.uid = 0;
    }
}

void EglRenderer::on_client_disconnected() noexcept {}

}  // namespace wc
