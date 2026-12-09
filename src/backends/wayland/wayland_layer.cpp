/*
    KWin - the KDE window manager
    This file is part of the KDE project.

    SPDX-FileCopyrightText: 2025 Xaver Hugl <xaver.hugl@gmail.com>

    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "wayland_layer.h"
#include "color_manager.h"
#include "core/graphicsbufferview.h"
#include "core/renderbackend.h"
#include "core/renderdevice.h"
#include "scene/surfaceitem.h"
#include "swapchain.h"
#include "wayland-client/linuxdmabuf.h"
#include "wayland-client/viewporter.h"
#include "wayland_backend.h"
#include "wayland_display.h"
#include "wayland_logging.h"
#include "wayland_output.h"

#include <KWayland/Client/compositor.h>
#include <KWayland/Client/subcompositor.h>
#include <KWayland/Client/subsurface.h>
#include <KWayland/Client/surface.h>

#include <drm_fourcc.h>

#include "wayland-content-type-v1-client-protocol.h"
#include "wayland-presentation-time-client-protocol.h"
#include "wayland-tearing-control-v1-client-protocol.h"

namespace KWin
{
namespace Wayland
{

static uint32_t kwinToWaylandContentType(ContentType type)
{
    switch (type) {
    case ContentType::None:
        return WP_CONTENT_TYPE_V1_TYPE_NONE;
    case ContentType::Photo:
        return WP_CONTENT_TYPE_V1_TYPE_PHOTO;
    case ContentType::Video:
        return WP_CONTENT_TYPE_V1_TYPE_VIDEO;
    case ContentType::Game:
        return WP_CONTENT_TYPE_V1_TYPE_GAME;
    }
    Q_UNREACHABLE();
}

struct WaylandSwapchainPair
{
    std::shared_ptr<Swapchain> renderSwapchain;
    std::shared_ptr<Swapchain> shmSwapchain;
};

static FormatModifierMap shmRenderCandidates(const WaylandDisplay *display, const FormatModifierMap &renderFormats)
{
    FormatModifierMap candidates;
    const FormatModifierMap &shmFormats = display->shmFormats();
    for (auto it = shmFormats.constBegin(); it != shmFormats.constEnd(); ++it) {
        if (it.key() != DRM_FORMAT_ARGB8888 && it.key() != DRM_FORMAT_XRGB8888) {
            continue;
        }
        const auto renderIt = renderFormats.constFind(it.key());
        if (renderIt != renderFormats.constEnd() && !renderIt.value().isEmpty()) {
            candidates.insert(it.key(), renderIt.value());
        }
    }
    return candidates;
}

static bool canReuseSwapchain(const Swapchain *swapchain,
                              const Swapchain *shmSwapchain,
                              const WaylandDisplay *display,
                              const RenderBackend *renderBackend,
                              const QSize &size,
                              uint32_t requiredAlphaBits,
                              BackendOutput::ColorPowerTradeoff tradeoff)
{
    if (!swapchain || swapchain->size() != size) {
        return false;
    }
    const FormatModifierMap renderFormats = renderBackend->supportedFormats();
    FormatModifierMap formatTable;
    if (!shmSwapchain && display->linuxDmabuf()) {
        formatTable = display->linuxDmabuf()->formats().intersected(renderFormats);
    } else if (shmSwapchain && display->shm()) {
        formatTable = shmRenderCandidates(display, renderFormats);
    } else {
        return false;
    }
    const auto suitableFormats = OutputLayer::filterAndSortFormats(formatTable, requiredAlphaBits, tradeoff);
    return !suitableFormats.isEmpty() && suitableFormats.front().drmFormat == swapchain->format();
}

static std::optional<WaylandSwapchainPair> createLayerSwapchain(const WaylandDisplay *display,
                                                                WaylandBackend *outputBackend,
                                                                RenderBackend *renderBackend,
                                                                const QSize &size,
                                                                uint32_t requiredAlphaBits,
                                                                BackendOutput::ColorPowerTradeoff tradeoff)
{
    if (!renderBackend->renderDevice()) {
        return std::nullopt;
    }

    const FormatModifierMap renderFormats = renderBackend->supportedFormats();
    if (WaylandClient::LinuxDmabufV1 *dmabuf = display->linuxDmabuf()) {
        const FormatModifierMap formatTable = dmabuf->formats().intersected(renderFormats);
        const auto suitableFormats = OutputLayer::filterAndSortFormats(formatTable, requiredAlphaBits, tradeoff);
        for (const auto &candidate : suitableFormats) {
            const auto it = formatTable.constFind(candidate.drmFormat);
            if (it == formatTable.constEnd()) {
                continue;
            }
            GraphicsBufferOptions options{
                .size = size,
                .format = it.key(),
                .modifiers = it.value(),
                .software = false,
                .scanout = false,
            };
            if (auto swapchain = Swapchain::create(renderBackend->renderDevice()->allocator(), options)) {
                return WaylandSwapchainPair{
                    .renderSwapchain = std::move(swapchain),
                    .shmSwapchain = nullptr,
                };
            }
        }
    }

    if (!display->shm()) {
        return std::nullopt;
    }

    const FormatModifierMap shmCandidates = shmRenderCandidates(display, renderFormats);
    const auto suitableFormats = OutputLayer::filterAndSortFormats(shmCandidates, requiredAlphaBits, tradeoff);
    for (const auto &candidate : suitableFormats) {
        GraphicsBufferOptions shmOptions{
            .size = size,
            .format = candidate.drmFormat,
            .modifiers = {DRM_FORMAT_MOD_LINEAR},
            .software = true,
            .scanout = false,
        };
        std::shared_ptr<Swapchain> shmSwapchain = Swapchain::create(outputBackend->shmAllocator(), shmOptions);
        if (!shmSwapchain) {
            continue;
        }
        GraphicsBufferOptions renderOptions{
            .size = size,
            .format = candidate.drmFormat,
            .modifiers = shmCandidates.value(candidate.drmFormat),
            .software = false,
            .scanout = false,
        };
        if (std::shared_ptr<Swapchain> renderSwapchain = Swapchain::create(renderBackend->renderDevice()->allocator(), renderOptions)) {
            return WaylandSwapchainPair{
                .renderSwapchain = std::move(renderSwapchain),
                .shmSwapchain = std::move(shmSwapchain),
            };
        }
    }
    return std::nullopt;
}

static std::shared_ptr<SwapchainSlot> downloadToShmSlot(RenderDevice *renderDevice,
                                                        Swapchain *shmSwapchain,
                                                        GraphicsBuffer *source,
                                                        FileDescriptor &&sync)
{
    auto shmSlot = shmSwapchain->acquire();
    if (!shmSlot) {
        return nullptr;
    }
    bool downloaded = false;
    {
        GraphicsBufferView view(shmSlot->buffer(), GraphicsBuffer::MapFlag::Write);
        if (!view.isNull()) {
            downloaded = renderDevice->download(source, std::move(sync), *view.image());
        }
    }
    if (!downloaded) {
        return nullptr;
    }
    shmSwapchain->release(shmSlot.get(), FileDescriptor{});
    return shmSlot;
}

WaylandLayer::WaylandLayer(WaylandOutput *output, RenderBackend *backend, WaylandDisplay *display, OutputLayerType type, int zpos)
    : OutputLayer(output, type, zpos, zpos, zpos)
    , m_backend(backend)
    , m_display(display)
    , m_surface(m_display->compositor()->createSurface())
    , m_subSurface(m_display->subCompositor()->createSubSurface(m_surface.get(), output->surface()))
{
    // make presentation atomic with WaylandOutput::present
    m_subSurface->setMode(KWayland::Client::SubSurface::Mode::Synchronized);
    if (auto manager = display->contentTypeManager()) {
        m_contentTypeSurface = wp_content_type_manager_v1_get_surface_content_type(manager, *m_surface);
    }
    if (auto manager = display->tearingControl()) {
        m_tearingControl = wp_tearing_control_manager_v1_get_tearing_control(manager, *m_surface);
    }
    if (auto manager = display->colorManager()) {
        const bool supportsMinFeatures = manager->supportsFeature(WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC)
            && manager->supportsFeature(WP_COLOR_MANAGER_V1_FEATURE_SET_PRIMARIES)
            && manager->supportsFeature(WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES)
            && manager->supportsTransferFunction(WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
        if (supportsMinFeatures) {
            m_colorSurface = wp_color_manager_v1_get_surface(manager->object(), *m_surface);
        }
    }
    m_viewport = display->viewporter()->createViewport(*m_surface);
}

WaylandLayer::~WaylandLayer()
{
    resetScanoutState();
    if (m_contentTypeSurface) {
        wp_content_type_v1_destroy(m_contentTypeSurface);
    }
    if (m_tearingControl) {
        wp_tearing_control_v1_destroy(m_tearingControl);
    }
    if (m_colorSurface) {
        wp_color_management_surface_v1_destroy(m_colorSurface);
    }
}

void WaylandLayer::resetScanoutState()
{
    if (m_presentedScanoutItem) {
        m_presentedScanoutItem->resetScanoutDamage(this);
        m_presentedScanoutItem = nullptr;
    }
    m_presentedScanoutBufferSize = QSize();
    m_pendingScanout = false;
}

bool WaylandLayer::test() const
{
    if (!isEnabled()) {
        return true;
    }
    if (!m_colorSurface && m_color != ColorDescription::sRGB) {
        return false;
    }
    if (offloadTransform() != OutputTransform::Kind::Normal) {
        // TODO allow this?
        return false;
    }
    if (sourceRect().isEmpty()) {
        return false;
    }
    return true;
}

void WaylandLayer::setBuffer(GraphicsBuffer *buffer, const Region &deviceDamagedRegion)
{
    m_pendingBuffer = buffer;
    m_pendingDamage = deviceDamagedRegion;
    m_pendingScanout = false;
}

void WaylandLayer::commit(PresentationMode presentationMode)
{
    if (!isEnabled()) {
        resetScanoutState();
        m_pendingBuffer.reset();
        m_pendingDamage = Region{};
        m_committedBuffer = nullptr;
        if (m_contentTypeSurface && m_previousContentType != ContentType::None) {
            wp_content_type_v1_set_content_type(m_contentTypeSurface, WP_CONTENT_TYPE_V1_TYPE_NONE);
            m_previousContentType = ContentType::None;
        }
        m_surface->attachBuffer((wl_buffer *)nullptr);
        m_surface->commit(KWayland::Client::Surface::CommitFlag::None);
        return;
    }
    WaylandOutput *output = static_cast<WaylandOutput *>(m_output.get());
    // this is a bit annoying, we need a new Wayland protocol
    // to do this properly with fractional scaling. Until we
    // have that, it may cause blurriness in some cases!
    const Rect logicalTarget = targetRect().scaled(1.0 / m_output->scale()).rounded();
    if (m_viewport) {
        m_viewport->setSource(sourceRect());
        m_viewport->setDestination(logicalTarget.size());
    }
    m_subSurface->setPosition(logicalTarget.topLeft());
    if (m_colorSurface && m_color != m_previousColor) {
        const auto imageDescription = m_display->colorManager()->createImageDescription(*m_color);
        wp_color_management_surface_v1_set_image_description(m_colorSurface, imageDescription, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
        wp_image_description_v1_destroy(imageDescription);
        m_previousColor = m_color;
    }
    if (m_tearingControl) {
        if (presentationMode == PresentationMode::Async) {
            wp_tearing_control_v1_set_presentation_hint(m_tearingControl, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
        } else {
            wp_tearing_control_v1_set_presentation_hint(m_tearingControl, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC);
        }
    }
    if (m_contentTypeSurface && m_contentType != m_previousContentType) {
        wp_content_type_v1_set_content_type(m_contentTypeSurface, kwinToWaylandContentType(m_contentType));
        m_previousContentType = m_contentType;
    }
    if (m_pendingBuffer) {
        if (m_pendingScanout) {
            const bool needsFullDamage = !m_scanoutCandidate
                || m_presentedScanoutItem != m_scanoutCandidate
                || m_presentedScanoutBufferSize != m_pendingBuffer->size();
            if (needsFullDamage) {
                if (m_presentedScanoutItem && m_presentedScanoutItem != m_scanoutCandidate) {
                    m_presentedScanoutItem->resetScanoutDamage(this);
                }
                if (m_scanoutCandidate) {
                    m_scanoutCandidate->resetScanoutDamage(this);
                    (void)m_scanoutCandidate->takeScanoutDamage(this);
                }
                m_pendingDamage = Rect(QPoint(), m_pendingBuffer->size());
                m_presentedScanoutItem = m_scanoutCandidate;
                m_presentedScanoutBufferSize = m_pendingBuffer->size();
            } else {
                m_pendingDamage = m_scanoutCandidate->takeScanoutDamage(this) & Rect(QPoint(), m_pendingBuffer->size());
            }
            m_pendingScanout = false;
        } else if (!m_committedBuffer || m_committedBuffer->size() != m_pendingBuffer->size()) {
            m_pendingDamage = Rect(QPoint(), m_pendingBuffer->size());
        }

        if (m_committedBuffer != m_pendingBuffer.get() || !m_pendingDamage.isEmpty()) {
            if (wl_buffer *nativeBuffer = output->backend()->importBuffer(m_pendingBuffer.get())) {
                m_surface->attachBuffer(nativeBuffer);
                if (!m_pendingDamage.isEmpty()) {
                    m_surface->damageBuffer(QRegion(m_pendingDamage));
                }
                m_committedBuffer = m_pendingBuffer.get();
            } else {
                resetScanoutState();
            }
        }
        // WaylandBackend::importBuffer takes care of the buffers life time from here on
        m_pendingBuffer.reset();
        m_pendingDamage = Region{};
    }
    m_surface->commit(KWayland::Client::Surface::CommitFlag::None);
}

KWayland::Client::Surface *WaylandLayer::surface() const
{
    return m_surface.get();
}

KWayland::Client::SubSurface *WaylandLayer::subSurface() const
{
    return m_subSurface.get();
}

std::optional<OutputLayerBeginFrameInfo> WaylandLayer::beginFrame(OutputFrame *frame)
{
    if (m_presentedScanoutItem || !m_presentedScanoutBufferSize.isEmpty()) {
        resetScanoutState();
        m_committedBuffer = nullptr;
    } else {
        m_pendingScanout = false;
    }

    if (m_color != m_previousColor) {
        // need to force a full repaint
        m_damageJournal.clear();
    }

    const QSize nativeSize = targetRect().size();
    const BackendOutput::ColorPowerTradeoff tradeoff = m_output->colorPowerTradeoff();
    if (!m_swapchain
        || m_swapchain->size() != nativeSize
        || m_swapchainRequiredAlphaBits != m_requiredAlphaBits
        || m_swapchainTradeoff != tradeoff) {
        if (canReuseSwapchain(m_swapchain.get(), m_shmSwapchain.get(), m_display, m_backend, nativeSize, m_requiredAlphaBits, tradeoff)) {
            m_swapchainRequiredAlphaBits = m_requiredAlphaBits;
            m_swapchainTradeoff = tradeoff;
        } else {
            auto swapchains = createLayerSwapchain(m_display,
                                                   static_cast<WaylandOutput *>(m_output.get())->backend(),
                                                   m_backend,
                                                   nativeSize,
                                                   m_requiredAlphaBits,
                                                   tradeoff);
            if (!swapchains) {
                qCWarning(KWIN_WAYLAND_BACKEND) << "Could not find a suitable render format";
                return std::nullopt;
            }
            m_swapchain = std::move(swapchains->renderSwapchain);
            m_shmSwapchain = std::move(swapchains->shmSwapchain);
            m_damageJournal.clear();
            m_swapchainRequiredAlphaBits = m_requiredAlphaBits;
            m_swapchainTradeoff = tradeoff;
        }
    }

    m_currentSlot = m_swapchain->acquire();
    if (!m_currentSlot) {
        return std::nullopt;
    }

    return OutputLayerBeginFrameInfo{
        .renderTarget = RenderTarget(m_currentSlot->buffer(), m_bufferTransform, m_color),
        .repaint = m_damageJournal.accumulate(m_currentSlot->age(), Region::infinite()),
    };
}

bool WaylandLayer::endFrame(const Region &damagedDeviceRegion, FileDescriptor &&sync, OutputFrame *frame)
{
    const QSize pictureSize = m_bufferTransform.map(m_swapchain->size());
    const Region bufferDamage = m_bufferTransform.map(damagedDeviceRegion & Rect(QPoint(), pictureSize), pictureSize);
    if (m_shmSwapchain) {
        auto shmSlot = downloadToShmSlot(m_backend->renderDevice(), m_shmSwapchain.get(), m_currentSlot->buffer(), sync.duplicate());
        m_swapchain->release(m_currentSlot.get(), sync);
        if (!shmSlot) {
            return false;
        }
        setBuffer(shmSlot->buffer(), bufferDamage);
    } else {
        setBuffer(m_currentSlot->buffer(), bufferDamage);
        m_swapchain->release(m_currentSlot.get(), sync);
    }

    m_damageJournal.add(damagedDeviceRegion);
    return true;
}

bool WaylandLayer::earlyScanoutChecks()
{
    return test();
}

bool WaylandLayer::importScanoutBuffer(GraphicsBuffer *buffer, FileDescriptor &&syncFd, const std::shared_ptr<OutputFrame> &frame)
{
    if ((buffer->dmabufAttributes() && !m_display->linuxDmabuf())
        || (buffer->shmAttributes() && !m_display->shm())) {
        return false;
    }
    m_damageJournal.clear();
    setBuffer(buffer, Region{});
    m_pendingScanout = true;
    return true;
}

SurfaceItem *WaylandLayer::presentedDirectScanoutItem() const
{
    return m_presentedScanoutItem.data();
}

FormatModifierMap WaylandLayer::supportedDrmFormats() const
{
    if (WaylandClient::LinuxDmabufV1 *dmabuf = m_display->linuxDmabuf()) {
        return dmabuf->formats();
    }
    return m_display->shmFormats();
}

void WaylandLayer::releaseBuffers()
{
    resetScanoutState();
    m_pendingBuffer.reset();
    m_pendingDamage = Region{};
    m_committedBuffer = nullptr;
    m_currentSlot.reset();
    m_swapchain.reset();
    m_shmSwapchain.reset();
    m_swapchainRequiredAlphaBits = 0;
}

WaylandCursorLayer::WaylandCursorLayer(WaylandOutput *output, RenderBackend *backend, WaylandDisplay *display)
    : OutputLayer(output, OutputLayerType::CursorOnly, 255, 255, 255)
    , m_outputBackend(output->backend())
    , m_renderBackend(backend)
    , m_display(display)
{
}

WaylandCursorLayer::~WaylandCursorLayer()
{
}

std::optional<OutputLayerBeginFrameInfo> WaylandCursorLayer::beginFrame(OutputFrame *frame)
{
    const auto bufferSize = targetRect().size();
    if (!m_swapchain || m_swapchain->size() != bufferSize) {
        auto swapchains = createLayerSwapchain(m_display,
                                               m_outputBackend,
                                               m_renderBackend,
                                               bufferSize,
                                               m_requiredAlphaBits,
                                               m_output->colorPowerTradeoff());
        if (!swapchains) {
            return std::nullopt;
        }
        m_swapchain = std::move(swapchains->renderSwapchain);
        m_shmSwapchain = std::move(swapchains->shmSwapchain);
    }

    m_buffer = m_swapchain->acquire();
    if (!m_buffer) {
        return std::nullopt;
    }

    return OutputLayerBeginFrameInfo{
        .renderTarget = RenderTarget(m_buffer->buffer(), m_bufferTransform),
        .repaint = Region::infinite(),
    };
}

bool WaylandCursorLayer::endFrame(const Region &damagedDeviceRegion, FileDescriptor &&sync, OutputFrame *frame)
{
    GraphicsBuffer *presentBuffer = m_buffer->buffer();
    std::shared_ptr<SwapchainSlot> shmSlot;
    if (m_shmSwapchain) {
        shmSlot = downloadToShmSlot(m_renderBackend->renderDevice(), m_shmSwapchain.get(), m_buffer->buffer(), sync.duplicate());
        m_swapchain->release(m_buffer.get(), sync);
        if (!shmSlot) {
            return false;
        }
        presentBuffer = shmSlot->buffer();
    }

    wl_buffer *buffer = m_outputBackend->importBuffer(presentBuffer);
    if (!buffer) {
        if (!m_shmSwapchain) {
            m_swapchain->release(m_buffer.get(), sync);
        }
        return false;
    }

    static_cast<WaylandOutput *>(m_output.get())->cursor()->update(buffer, presentBuffer->size() / m_output->scale(), (hotspot() / m_output->scale()).toPoint());

    if (!m_shmSwapchain) {
        m_swapchain->release(m_buffer.get(), sync);
    }
    return true;
}

FormatModifierMap WaylandCursorLayer::supportedDrmFormats() const
{
    return m_renderBackend->supportedFormats();
}

void WaylandCursorLayer::releaseBuffers()
{
    m_buffer.reset();
    m_swapchain.reset();
    m_shmSwapchain.reset();
}

}
}
