/*
    SPDX-FileCopyrightText: 2022 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#include "wayland_display.h"
#include "utils/memorymap.h"
#include "wayland-client/linuxdmabuf.h"
#include "wayland-client/singlepixel.h"
#include "wayland-client/viewporter.h"
#include "wayland_logging.h"

#include <KWayland/Client/compositor.h>
#include <KWayland/Client/pointerconstraints.h>
#include <KWayland/Client/pointergestures.h>
#include <KWayland/Client/registry.h>
#include <KWayland/Client/relativepointer.h>
#include <KWayland/Client/seat.h>
#include <KWayland/Client/subcompositor.h>
#include <KWayland/Client/xdgdecoration.h>
#include <KWayland/Client/xdgshell.h>

#include <QMutex>
#include <QThread>
#include <QWaitCondition>

#include <drm_fourcc.h>
#include <fcntl.h>
#include <poll.h>
#include <span>
#include <unistd.h>
#include <wayland-client.h>
#include <xf86drm.h>

#include "color_manager.h"

// Generated in src/wayland.
#include "wayland-content-type-v1-client-protocol.h"
#include "wayland-fractional-scale-v1-client-protocol.h"
#include "wayland-keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "wayland-linux-dmabuf-v1-client-protocol.h"
#include "wayland-pointer-constraints-unstable-v1-client-protocol.h"
#include "wayland-pointer-gestures-unstable-v1-server-protocol.h"
#include "wayland-presentation-time-client-protocol.h"
#include "wayland-relative-pointer-unstable-v1-client-protocol.h"
#include "wayland-single-pixel-buffer-v1-client-protocol.h"
#include "wayland-tearing-control-v1-client-protocol.h"
#include "wayland-viewporter-client-protocol.h"
#include "wayland-xdg-decoration-unstable-v1-client-protocol.h"
#include "wayland-xdg-output-unstable-v1-client-protocol.h"
#include "wayland-xdg-shell-client-protocol.h"
#include "wayland-xdg-toplevel-icon-v1-client-protocol.h"

namespace KWin
{
namespace Wayland
{

class WaylandEventThread : public QThread
{
    Q_OBJECT

public:
    WaylandEventThread(wl_display *display)
        : m_display(display)
        , m_fd(wl_display_get_fd(display))
        , m_quitPipe{-1, -1}
        , m_reading(true)
        , m_quitting(false)
    {
        if (pipe2(m_quitPipe, O_CLOEXEC) == -1) {
            qCWarning(KWIN_WAYLAND_BACKEND) << "Failed to create quit pipe in WaylandEventThread";
        }
    }

    ~WaylandEventThread() override
    {
        if (m_quitPipe[0] != -1) {
            close(m_quitPipe[0]);
            close(m_quitPipe[1]);
        }
    }

    void dispatch()
    {
        while (true) {
            if (wl_display_dispatch_pending(m_display) < 0) {
                qFatal("Wayland connection broke");
            }

            wl_display_flush(m_display);

            if (m_reading.loadAcquire()) {
                break;
            }

            if (wl_display_prepare_read(m_display) == 0) {
                QMutexLocker lock(&m_mutex);
                m_reading.storeRelease(true);
                m_cond.wakeOne();
                break;
            }
        }
    }

    void stop()
    {
        if (m_quitPipe[1] != -1) {
            write(m_quitPipe[1], "\0", 1);
        }

        m_mutex.lock();
        m_quitting = true;
        m_cond.wakeOne();
        m_mutex.unlock();

        wait();
    }

Q_SIGNALS:
    void available();

protected:
    void run() override
    {
        while (true) {
            m_reading.storeRelease(false);

            Q_EMIT available();

            m_mutex.lock();
            while (!m_reading.loadRelaxed() && !m_quitting) {
                m_cond.wait(&m_mutex);
            }
            m_mutex.unlock();

            if (m_quitting) {
                break;
            }

            pollfd fds[2] = {{m_fd, POLLIN, 0}, {m_quitPipe[0], POLLIN, 0}};
            poll(fds, 2, -1);

            if (fds[1].revents & POLLIN) {
                wl_display_cancel_read(m_display);
                break;
            }

            if (fds[0].revents & POLLIN) {
                wl_display_read_events(m_display);
            } else {
                wl_display_cancel_read(m_display);
            }
        }
    }

private:
    wl_display *const m_display;
    int m_fd;
    int m_quitPipe[2];
    QAtomicInteger<bool> m_reading;
    QMutex m_mutex;
    QWaitCondition m_cond;
    bool m_quitting;
};

WaylandHostOutput::~WaylandHostOutput()
{
    if (xdgOutput) {
        zxdg_output_v1_destroy(xdgOutput);
    }
    if (output) {
        if (version >= WL_OUTPUT_RELEASE_SINCE_VERSION) {
            wl_output_release(output);
        } else {
            wl_output_destroy(output);
        }
    }
}

bool WaylandHostOutput::isRotated90() const
{
    return transform == WL_OUTPUT_TRANSFORM_90
        || transform == WL_OUTPUT_TRANSFORM_270
        || transform == WL_OUTPUT_TRANSFORM_FLIPPED_90
        || transform == WL_OUTPUT_TRANSFORM_FLIPPED_270;
}

QPoint WaylandHostOutput::effectivePosition() const
{
    return logicalPosition.value_or(geometryPosition);
}

QSize WaylandHostOutput::effectivePixelSize(const QSize &fallback) const
{
    QSize size = modeSize;
    if (!size.isValid() || size.isEmpty()) {
        return fallback;
    }
    if (isRotated90()) {
        size.transpose();
    }
    return size;
}

qreal WaylandHostOutput::effectiveScale() const
{
    if (logicalSize.has_value()
        && logicalSize->width() > 0
        && logicalSize->height() > 0
        && modeSize.width() > 0
        && modeSize.height() > 0) {
        QSize oriented = modeSize;
        if (isRotated90()) {
            oriented.transpose();
        }
        const qreal sx = qreal(oriented.width()) / qreal(logicalSize->width());
        const qreal sy = qreal(oriented.height()) / qreal(logicalSize->height());
        const qreal computed = 0.5 * (sx + sy);
        if (computed > 0.0) {
            return computed;
        }
    }
    return scale > 0 ? qreal(scale) : 1.0;
}

WaylandDisplay::WaylandDisplay()
{
}

WaylandDisplay::~WaylandDisplay()
{
    m_eventThread->stop();
    m_eventThread.reset();

    m_hostOutputs.clear();
    if (m_xdgOutputManager) {
        zxdg_output_manager_v1_destroy(m_xdgOutputManager);
    }

    m_compositor.reset();
    m_subCompositor.reset();
    m_pointerConstraints.reset();
    m_pointerGestures.reset();
    m_relativePointerManager.reset();
    m_seat.reset();
    m_xdgDecorationManager.reset();
    m_xdgShell.reset();
    m_linuxDmabuf.reset();
    m_colorManager.reset();
    m_viewporter.reset();
    m_singlePixelManager.reset();

    if (m_shm) {
        wl_shm_destroy(m_shm);
    }
    if (m_presentationTime) {
        wp_presentation_destroy(m_presentationTime);
    }
    if (m_contentTypeManager) {
        wp_content_type_manager_v1_destroy(m_contentTypeManager);
    }
    if (m_tearingControl) {
        wp_tearing_control_manager_v1_destroy(m_tearingControl);
    }
    if (m_fractionalScaleV1) {
        wp_fractional_scale_manager_v1_destroy(m_fractionalScaleV1);
    }
    if (m_toplevelIconManager) {
        xdg_toplevel_icon_manager_v1_destroy(m_toplevelIconManager);
    }
    if (m_keyboardShortcutsInhibitManager) {
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(m_keyboardShortcutsInhibitManager);
    }
    if (m_registry) {
        wl_registry_destroy(m_registry);
    }
    if (m_display) {
        wl_display_disconnect(m_display);
    }
}

void WaylandDisplay::flush()
{
    m_eventThread->dispatch();
}

bool WaylandDisplay::initialize(const QString &socketName)
{
    m_display = wl_display_connect(socketName.toUtf8());
    if (!m_display) {
        return false;
    }

    m_eventThread = std::make_unique<WaylandEventThread>(m_display);
    connect(m_eventThread.get(), &WaylandEventThread::available, this, &WaylandDisplay::flush, Qt::QueuedConnection);
    m_eventThread->start();

    static wl_registry_listener registryListener{
        .global = registry_global,
        .global_remove = registry_global_remove,
    };
    m_registry = wl_display_get_registry(m_display);
    wl_registry_add_listener(m_registry, &registryListener, this);
    wl_display_roundtrip(m_display);
    wl_display_roundtrip(m_display); // get dmabuf and shm formats

    if (!m_compositor) {
        qCWarning(KWIN_WAYLAND_BACKEND, "wl_compositor isn't supported by the host compositor");
        return false;
    }
    if (!m_subCompositor) {
        qCWarning(KWIN_WAYLAND_BACKEND, "wl_subcompositor isn't supported by the host compositor");
        return false;
    }
    if (!m_xdgShell) {
        qCWarning(KWIN_WAYLAND_BACKEND, "xdg_shell isn't supported by the host compositor");
        return false;
    }
    if (!m_singlePixelManager) {
        qCWarning(KWIN_WAYLAND_BACKEND, "wp_single_pixel_buffer_manager_v1 isn't supported by the host compositor");
        return false;
    }
    if (!m_viewporter) {
        qCWarning(KWIN_WAYLAND_BACKEND, "wp_viewporter isn't supported by the host compositor");
        return false;
    }
    if (!m_seat) {
        qCWarning(KWIN_WAYLAND_BACKEND, "wl_seat isn't supported by the host compositor");
        return false;
    }
    if (!m_pointerConstraints) {
        qCWarning(KWIN_WAYLAND_BACKEND, "zwp_pointer_constraints_v1 isn't supported by the host compositor");
        return false;
    }
    if (!m_presentationTime) {
        qCWarning(KWIN_WAYLAND_BACKEND, "wp_presentation_time isn't supported by the host compositor");
        return false;
    }
    if (!m_linuxDmabuf && !m_shm) {
        qCWarning(KWIN_WAYLAND_BACKEND, "Neither zwp_linux_dmabuf_v1 nor wl_shm is supported by the host compositor");
        return false;
    }
    if (!m_toplevelIconManager) {
        qCWarning(KWIN_WAYLAND_BACKEND, "xdg_toplevel_icon_manager_v1 isn't supported by the host compositor");
        // Not fatal, can live without it.
    }
    if (!m_keyboardShortcutsInhibitManager) {
        qCWarning(KWIN_WAYLAND_BACKEND, "zwp_keyboard_shortcuts_inhibit_manager_v1 isn't supported by the host compositor");
        // Not fatal, can live without it.
    }
    return true;
}

wl_display *WaylandDisplay::nativeDisplay() const
{
    return m_display;
}

KWayland::Client::Compositor *WaylandDisplay::compositor() const
{
    return m_compositor.get();
}

KWayland::Client::SubCompositor *WaylandDisplay::subCompositor() const
{
    return m_subCompositor.get();
}

KWayland::Client::PointerConstraints *WaylandDisplay::pointerConstraints() const
{
    return m_pointerConstraints.get();
}

KWayland::Client::PointerGestures *WaylandDisplay::pointerGestures() const
{
    return m_pointerGestures.get();
}

KWayland::Client::RelativePointerManager *WaylandDisplay::relativePointerManager() const
{
    return m_relativePointerManager.get();
}

wl_shm *WaylandDisplay::shm() const
{
    return m_shm;
}

const FormatModifierMap &WaylandDisplay::shmFormats() const
{
    return m_shmFormats;
}

KWayland::Client::Seat *WaylandDisplay::seat() const
{
    return m_seat.get();
}

KWayland::Client::XdgShell *WaylandDisplay::xdgShell() const
{
    return m_xdgShell.get();
}

KWayland::Client::XdgDecorationManager *WaylandDisplay::xdgDecorationManager() const
{
    return m_xdgDecorationManager.get();
}

WaylandClient::LinuxDmabufV1 *WaylandDisplay::linuxDmabuf() const
{
    return m_linuxDmabuf.get();
}

wp_presentation *WaylandDisplay::presentationTime() const
{
    return m_presentationTime;
}

wp_content_type_manager_v1 *WaylandDisplay::contentTypeManager() const
{
    return m_contentTypeManager;
}

wp_tearing_control_manager_v1 *WaylandDisplay::tearingControl() const
{
    return m_tearingControl;
}

WaylandClient::Viewporter *WaylandDisplay::viewporter() const
{
    return m_viewporter.get();
}

ColorManager *WaylandDisplay::colorManager() const
{
    return m_colorManager.get();
}

wp_fractional_scale_manager_v1 *WaylandDisplay::fractionalScale() const
{
    return m_fractionalScaleV1;
}

WaylandClient::SinglePixelBufferManager *WaylandDisplay::singlePixelManager() const
{
    return m_singlePixelManager.get();
}

xdg_toplevel_icon_manager_v1 *WaylandDisplay::toplevelIconManager() const
{
    return m_toplevelIconManager;
}

zwp_keyboard_shortcuts_inhibit_manager_v1 *WaylandDisplay::keyboardShortcutsInhibitManager() const
{
    return m_keyboardShortcutsInhibitManager;
}

QList<WaylandHostOutput *> WaylandDisplay::hostOutputs() const
{
    QList<WaylandHostOutput *> result;
    result.reserve(m_hostOutputs.size());
    for (const auto &[_, hostOutput] : m_hostOutputs) {
        if (hostOutput->ready) {
            result.push_back(hostOutput.get());
        }
    }
    return result;
}

void WaylandDisplay::attachXdgOutput(WaylandHostOutput *hostOutput)
{
    if (!m_xdgOutputManager || !hostOutput->output || hostOutput->xdgOutput) {
        return;
    }
    hostOutput->xdgOutputVersion = m_xdgOutputManagerVersion;
    hostOutput->xdgOutput = zxdg_output_manager_v1_get_xdg_output(m_xdgOutputManager, hostOutput->output);
    static constexpr zxdg_output_v1_listener xdgOutputListener{
        .logical_position = xdg_output_logical_position,
        .logical_size = xdg_output_logical_size,
        .done = xdg_output_done,
        .name = xdg_output_name,
        .description = xdg_output_description,
    };
    zxdg_output_v1_add_listener(hostOutput->xdgOutput, &xdgOutputListener, hostOutput);
}

void WaylandDisplay::commitHostOutput(WaylandHostOutput *hostOutput)
{
    const bool xdgReady = !hostOutput->xdgOutput || hostOutput->xdgDone;
    if (!hostOutput->wlDone || !xdgReady) {
        return;
    }
    if (!hostOutput->ready) {
        hostOutput->ready = true;
        hostOutput->pendingChanged = false;
        Q_EMIT hostOutputAdded(hostOutput);
    } else if (hostOutput->pendingChanged) {
        hostOutput->pendingChanged = false;
        Q_EMIT hostOutputChanged(hostOutput);
    }
}

void WaylandDisplay::output_geometry(void *data, wl_output *, int32_t x, int32_t y, int32_t physicalWidth, int32_t physicalHeight, int32_t, const char *make, const char *model, int32_t transform)
{
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->geometryPosition = QPoint(x, y);
    hostOutput->physicalSize = QSize(physicalWidth, physicalHeight);
    hostOutput->manufacturer = make ? QString::fromUtf8(make) : QString();
    hostOutput->model = model ? QString::fromUtf8(model) : QString();
    hostOutput->transform = transform;
    hostOutput->pendingChanged = true;
}

void WaylandDisplay::output_mode(void *data, wl_output *, uint32_t flags, int32_t width, int32_t height, int32_t refresh)
{
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) {
        return;
    }
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->modeSize = QSize(width, height);
    hostOutput->refreshRate = refresh > 0 ? uint32_t(refresh) : 60'000u;
    hostOutput->pendingChanged = true;
    if (hostOutput->version < 2) {
        hostOutput->wlDone = true;
        hostOutput->display->commitHostOutput(hostOutput);
    }
}

void WaylandDisplay::output_done(void *data, wl_output *)
{
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->wlDone = true;
    if (hostOutput->xdgOutput && hostOutput->xdgOutputVersion >= 3) {
        hostOutput->xdgDone = true;
    }
    hostOutput->display->commitHostOutput(hostOutput);
}

void WaylandDisplay::output_scale(void *data, wl_output *, int32_t factor)
{
    if (factor <= 0) {
        return;
    }
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->scale = factor;
    hostOutput->pendingChanged = true;
}

void WaylandDisplay::output_name(void *data, wl_output *, const char *name)
{
    if (!name) {
        return;
    }
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->name = QString::fromUtf8(name);
    hostOutput->pendingChanged = true;
}

void WaylandDisplay::output_description(void *data, wl_output *, const char *description)
{
    if (!description) {
        return;
    }
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->description = QString::fromUtf8(description);
    hostOutput->pendingChanged = true;
}

void WaylandDisplay::xdg_output_logical_position(void *data, zxdg_output_v1 *, int32_t x, int32_t y)
{
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->logicalPosition = QPoint(x, y);
    hostOutput->pendingChanged = true;
}

void WaylandDisplay::xdg_output_logical_size(void *data, zxdg_output_v1 *, int32_t width, int32_t height)
{
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->logicalSize = QSize(width, height);
    hostOutput->pendingChanged = true;
}

void WaylandDisplay::xdg_output_done(void *data, zxdg_output_v1 *)
{
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    hostOutput->xdgDone = true;
    hostOutput->display->commitHostOutput(hostOutput);
}

void WaylandDisplay::xdg_output_name(void *data, zxdg_output_v1 *, const char *name)
{
    if (!name) {
        return;
    }
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    if (hostOutput->name.isEmpty()) {
        hostOutput->name = QString::fromUtf8(name);
        hostOutput->pendingChanged = true;
    }
}

void WaylandDisplay::xdg_output_description(void *data, zxdg_output_v1 *, const char *description)
{
    if (!description) {
        return;
    }
    auto *hostOutput = static_cast<WaylandHostOutput *>(data);
    if (hostOutput->description.isEmpty()) {
        hostOutput->description = QString::fromUtf8(description);
        hostOutput->pendingChanged = true;
    }
}

static uint32_t wlShmFormatToDrmFormat(uint32_t format)
{
    switch (format) {
    case WL_SHM_FORMAT_ARGB8888:
        return DRM_FORMAT_ARGB8888;
    case WL_SHM_FORMAT_XRGB8888:
        return DRM_FORMAT_XRGB8888;
    default:
        return format;
    }
}

void WaylandDisplay::shm_format(void *data, wl_shm *shm, uint32_t format)
{
    WaylandDisplay *display = static_cast<WaylandDisplay *>(data);
    const uint32_t drmFormat = wlShmFormatToDrmFormat(format);
    if (FormatInfo::get(drmFormat)) {
        display->m_shmFormats[drmFormat].insert(DRM_FORMAT_MOD_LINEAR);
    }
}

void WaylandDisplay::registry_global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
    WaylandDisplay *display = static_cast<WaylandDisplay *>(data);

    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        if (version < 4) {
            qFatal("wl_compositor version 4 or later is required");
        }
        display->m_compositor = std::make_unique<KWayland::Client::Compositor>();
        display->m_compositor->setup(static_cast<wl_compositor *>(wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 4u))));
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        display->m_shm = static_cast<wl_shm *>(wl_registry_bind(registry, name, &wl_shm_interface, std::min(version, 1u)));
        static constexpr wl_shm_listener shmListener{
            .format = shm_format,
        };
        wl_shm_add_listener(display->m_shm, &shmListener, display);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        display->m_seat = std::make_unique<KWayland::Client::Seat>();
        display->m_seat->setup(static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5u))));
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        display->m_xdgShell = std::make_unique<KWayland::Client::XdgShellStable>();
        display->m_xdgShell->setup(static_cast<xdg_wm_base *>(wl_registry_bind(registry, name, &xdg_wm_base_interface, std::min(version, 1u))));
    } else if (strcmp(interface, zwp_pointer_constraints_v1_interface.name) == 0) {
        display->m_pointerConstraints = std::make_unique<KWayland::Client::PointerConstraints>();
        display->m_pointerConstraints->setup(static_cast<zwp_pointer_constraints_v1 *>(wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, std::min(version, 1u))));
    } else if (strcmp(interface, zwp_pointer_gestures_v1_interface.name) == 0) {
        display->m_pointerGestures = std::make_unique<KWayland::Client::PointerGestures>();
        display->m_pointerGestures->setup(static_cast<zwp_pointer_gestures_v1 *>(wl_registry_bind(registry, name, &zwp_pointer_gestures_v1_interface, std::min(version, 1u))));
    } else if (strcmp(interface, zwp_relative_pointer_manager_v1_interface.name) == 0) {
        display->m_relativePointerManager = std::make_unique<KWayland::Client::RelativePointerManager>();
        display->m_relativePointerManager->setup(static_cast<zwp_relative_pointer_manager_v1 *>(wl_registry_bind(registry, name, &zwp_relative_pointer_manager_v1_interface, std::min(version, 1u))));
    } else if (strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0) {
        display->m_xdgDecorationManager = std::make_unique<KWayland::Client::XdgDecorationManager>();
        display->m_xdgDecorationManager->setup(static_cast<zxdg_decoration_manager_v1 *>(wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, std::min(version, 1u))));
    } else if (strcmp(interface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        if (version < 4) {
            qWarning("zwp_linux_dmabuf_v1 v4 or newer is needed");
            return;
        }
        display->m_linuxDmabuf = std::make_unique<WaylandClient::LinuxDmabufV1>(registry, name, std::min(version, 4u));
    } else if (strcmp(interface, wp_presentation_interface.name) == 0) {
        display->m_presentationTime = reinterpret_cast<wp_presentation *>(wl_registry_bind(registry, name, &wp_presentation_interface, std::min(version, 2u)));
    } else if (strcmp(interface, wp_content_type_manager_v1_interface.name) == 0) {
        display->m_contentTypeManager = reinterpret_cast<wp_content_type_manager_v1 *>(wl_registry_bind(registry, name, &wp_content_type_manager_v1_interface, 1));
    } else if (strcmp(interface, wp_tearing_control_manager_v1_interface.name) == 0) {
        display->m_tearingControl = reinterpret_cast<wp_tearing_control_manager_v1 *>(wl_registry_bind(registry, name, &wp_tearing_control_manager_v1_interface, 1));
    } else if (strcmp(interface, wp_color_manager_v1_interface.name) == 0) {
        const auto global = reinterpret_cast<wp_color_manager_v1 *>(wl_registry_bind(registry, name, &wp_color_manager_v1_interface, 1));
        display->m_colorManager = std::make_unique<ColorManager>(global);
    } else if (strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        display->m_fractionalScaleV1 = reinterpret_cast<wp_fractional_scale_manager_v1 *>(wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1));
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        display->m_viewporter = std::make_unique<WaylandClient::Viewporter>(registry, name, 1u);
    } else if (strcmp(interface, wl_subcompositor_interface.name) == 0) {
        display->m_subCompositor = std::make_unique<KWayland::Client::SubCompositor>();
        display->m_subCompositor->setup(static_cast<wl_subcompositor *>(wl_registry_bind(registry, name, &wl_subcompositor_interface, 1)));
    } else if (strcmp(interface, wp_single_pixel_buffer_manager_v1_interface.name) == 0) {
        display->m_singlePixelManager = std::make_unique<WaylandClient::SinglePixelBufferManager>(registry, name, 1);
    } else if (strcmp(interface, xdg_toplevel_icon_manager_v1_interface.name) == 0) {
        display->m_toplevelIconManager = reinterpret_cast<xdg_toplevel_icon_manager_v1 *>(wl_registry_bind(registry, name, &xdg_toplevel_icon_manager_v1_interface, 1));
    } else if (strcmp(interface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0) {
        display->m_keyboardShortcutsInhibitManager = reinterpret_cast<zwp_keyboard_shortcuts_inhibit_manager_v1 *>(wl_registry_bind(registry, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        const uint32_t boundVersion = std::min(version, 4u);
        auto hostOutput = std::make_unique<WaylandHostOutput>();
        hostOutput->display = display;
        hostOutput->registryName = name;
        hostOutput->version = boundVersion;
        hostOutput->output = static_cast<wl_output *>(wl_registry_bind(registry, name, &wl_output_interface, boundVersion));
        static constexpr wl_output_listener outputListener{
            .geometry = output_geometry,
            .mode = output_mode,
            .done = output_done,
            .scale = output_scale,
            .name = output_name,
            .description = output_description,
        };
        wl_output_add_listener(hostOutput->output, &outputListener, hostOutput.get());
        WaylandHostOutput *raw = hostOutput.get();
        display->m_hostOutputs.emplace(name, std::move(hostOutput));
        display->attachXdgOutput(raw);
    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        if (display->m_xdgOutputManager) {
            return;
        }
        display->m_xdgOutputManagerName = name;
        display->m_xdgOutputManagerVersion = std::min(version, 3u);
        display->m_xdgOutputManager = reinterpret_cast<zxdg_output_manager_v1 *>(wl_registry_bind(registry, name, &zxdg_output_manager_v1_interface, display->m_xdgOutputManagerVersion));
        for (const auto &[_, hostOutput] : display->m_hostOutputs) {
            display->attachXdgOutput(hostOutput.get());
        }
    }
}

void WaylandDisplay::registry_global_remove(void *data, wl_registry *registry, uint32_t name)
{
    WaylandDisplay *display = static_cast<WaylandDisplay *>(data);
    if (auto it = display->m_hostOutputs.find(name); it != display->m_hostOutputs.end()) {
        auto hostOutput = std::move(it->second);
        display->m_hostOutputs.erase(it);
        if (hostOutput->ready) {
            Q_EMIT display->hostOutputRemoved(hostOutput.get());
        }
        return;
    }
    if (display->m_xdgOutputManager && name == display->m_xdgOutputManagerName) {
        zxdg_output_manager_v1_destroy(display->m_xdgOutputManager);
        display->m_xdgOutputManager = nullptr;
        display->m_xdgOutputManagerName = 0;
        display->m_xdgOutputManagerVersion = 0;
    }
}

}
}

#include "wayland_display.moc"

#include "moc_wayland_display.cpp"
