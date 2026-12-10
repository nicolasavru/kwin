/*
    SPDX-FileCopyrightText: 2022 Vlad Zahorodnii <vlad.zahorodnii@kde.org>

    SPDX-License-Identifier: GPL-2.0-or-later
*/

#pragma once

#include "core/drm_formats.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QPoint>
#include <QSize>
#include <QString>

#include <map>
#include <memory>
#include <optional>

struct wl_display;
struct wl_output;
struct wl_registry;
struct wl_shm;
struct zxdg_output_manager_v1;
struct zxdg_output_v1;
struct zwp_linux_dmabuf_v1;
struct wp_presentation;
struct wp_content_type_manager_v1;
struct wp_tearing_control_manager_v1;
struct wp_fractional_scale_manager_v1;
struct wp_single_pixel_buffer_manager_v1;
struct xdg_toplevel_icon_manager_v1;
struct zwp_keyboard_shortcuts_inhibit_manager_v1;

namespace KWayland
{
namespace Client
{

class Compositor;
class PointerConstraints;
class PointerGestures;
class RelativePointerManager;
class Seat;
class XdgDecorationManager;
class XdgShell;
class SubCompositor;

}
}

namespace KWin::WaylandClient
{

class LinuxDmabufV1;
class Viewporter;
class SinglePixelBufferManager;

}

namespace KWin
{
namespace Wayland
{

class WaylandEventThread;
class WaylandLinuxDmabufFeedbackV1;
class ColorManager;

struct WaylandHostOutput
{
    WaylandDisplay *display = nullptr;
    uint32_t registryName = 0;
    uint32_t version = 0;
    wl_output *output = nullptr;
    zxdg_output_v1 *xdgOutput = nullptr;
    uint32_t xdgOutputVersion = 0;
    QString name;
    QString description;
    QString manufacturer;
    QString model;
    QSize physicalSize;
    QSize modeSize;
    uint32_t refreshRate = 60'000;
    int32_t scale = 1;
    int32_t transform = 0;
    QPoint geometryPosition;
    std::optional<QPoint> logicalPosition;
    std::optional<QSize> logicalSize;
    bool wlDone = false;
    bool xdgDone = false;
    bool ready = false;
    bool pendingChanged = false;

    ~WaylandHostOutput();

    bool isRotated90() const;
    QPoint effectivePosition() const;
    QSize effectivePixelSize(const QSize &fallback) const;
    qreal effectiveScale() const;
};

class WaylandDisplay : public QObject
{
    Q_OBJECT

public:
    WaylandDisplay();
    ~WaylandDisplay() override;

    bool initialize(const QString &socketName);

    wl_display *nativeDisplay() const;
    KWayland::Client::Compositor *compositor() const;
    KWayland::Client::PointerConstraints *pointerConstraints() const;
    KWayland::Client::PointerGestures *pointerGestures() const;
    KWayland::Client::RelativePointerManager *relativePointerManager() const;
    KWayland::Client::Seat *seat() const;
    KWayland::Client::XdgDecorationManager *xdgDecorationManager() const;
    KWayland::Client::SubCompositor *subCompositor() const;
    wl_shm *shm() const;
    const FormatModifierMap &shmFormats() const;
    KWayland::Client::XdgShell *xdgShell() const;
    WaylandClient::LinuxDmabufV1 *linuxDmabuf() const;
    wp_presentation *presentationTime() const;
    wp_content_type_manager_v1 *contentTypeManager() const;
    wp_tearing_control_manager_v1 *tearingControl() const;
    ColorManager *colorManager() const;
    wp_fractional_scale_manager_v1 *fractionalScale() const;
    WaylandClient::Viewporter *viewporter() const;
    WaylandClient::SinglePixelBufferManager *singlePixelManager() const;
    xdg_toplevel_icon_manager_v1 *toplevelIconManager() const;
    zwp_keyboard_shortcuts_inhibit_manager_v1 *keyboardShortcutsInhibitManager() const;
    QList<WaylandHostOutput *> hostOutputs() const;

Q_SIGNALS:
    void hostOutputAdded(KWin::Wayland::WaylandHostOutput *output);
    void hostOutputChanged(KWin::Wayland::WaylandHostOutput *output);
    void hostOutputRemoved(KWin::Wayland::WaylandHostOutput *output);

public Q_SLOTS:
    void flush();

private:
    void attachXdgOutput(WaylandHostOutput *hostOutput);
    void commitHostOutput(WaylandHostOutput *hostOutput);

    static void registry_global(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version);
    static void registry_global_remove(void *data, wl_registry *registry, uint32_t name);
    static void shm_format(void *data, wl_shm *shm, uint32_t format);
    static void output_geometry(void *data, wl_output *wlOutput, int32_t x, int32_t y, int32_t physicalWidth, int32_t physicalHeight, int32_t subpixel, const char *make, const char *model, int32_t transform);
    static void output_mode(void *data, wl_output *wlOutput, uint32_t flags, int32_t width, int32_t height, int32_t refresh);
    static void output_done(void *data, wl_output *wlOutput);
    static void output_scale(void *data, wl_output *wlOutput, int32_t factor);
    static void output_name(void *data, wl_output *wlOutput, const char *name);
    static void output_description(void *data, wl_output *wlOutput, const char *description);
    static void xdg_output_logical_position(void *data, zxdg_output_v1 *xdgOutput, int32_t x, int32_t y);
    static void xdg_output_logical_size(void *data, zxdg_output_v1 *xdgOutput, int32_t width, int32_t height);
    static void xdg_output_done(void *data, zxdg_output_v1 *xdgOutput);
    static void xdg_output_name(void *data, zxdg_output_v1 *xdgOutput, const char *name);
    static void xdg_output_description(void *data, zxdg_output_v1 *xdgOutput, const char *description);

    wl_display *m_display = nullptr;
    wl_registry *m_registry = nullptr;
    wl_shm *m_shm = nullptr;
    FormatModifierMap m_shmFormats;
    zxdg_output_manager_v1 *m_xdgOutputManager = nullptr;
    uint32_t m_xdgOutputManagerName = 0;
    uint32_t m_xdgOutputManagerVersion = 0;
    std::map<uint32_t, std::unique_ptr<WaylandHostOutput>> m_hostOutputs;
    wp_presentation *m_presentationTime = nullptr;
    wp_content_type_manager_v1 *m_contentTypeManager = nullptr;
    wp_tearing_control_manager_v1 *m_tearingControl = nullptr;
    wp_fractional_scale_manager_v1 *m_fractionalScaleV1 = nullptr;
    std::unique_ptr<WaylandClient::Viewporter> m_viewporter;
    std::unique_ptr<WaylandClient::SinglePixelBufferManager> m_singlePixelManager;
    xdg_toplevel_icon_manager_v1 *m_toplevelIconManager = nullptr;
    zwp_keyboard_shortcuts_inhibit_manager_v1 *m_keyboardShortcutsInhibitManager = nullptr;
    std::unique_ptr<ColorManager> m_colorManager;
    std::unique_ptr<WaylandEventThread> m_eventThread;
    std::unique_ptr<WaylandClient::LinuxDmabufV1> m_linuxDmabuf;
    std::unique_ptr<KWayland::Client::Compositor> m_compositor;
    std::unique_ptr<KWayland::Client::SubCompositor> m_subCompositor;
    std::unique_ptr<KWayland::Client::PointerConstraints> m_pointerConstraints;
    std::unique_ptr<KWayland::Client::PointerGestures> m_pointerGestures;
    std::unique_ptr<KWayland::Client::RelativePointerManager> m_relativePointerManager;
    std::unique_ptr<KWayland::Client::Seat> m_seat;
    std::unique_ptr<KWayland::Client::XdgDecorationManager> m_xdgDecorationManager;
    std::unique_ptr<KWayland::Client::XdgShell> m_xdgShell;
};

}
}
