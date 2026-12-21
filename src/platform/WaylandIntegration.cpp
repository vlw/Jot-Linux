// Wayland plumbing for text insertion on KDE Plasma (see header).
#include "WaylandIntegration.h"

#include "ext-data-control-v1-client-protocol.h"
#include "fake-input-client-protocol.h"

#include <QCoreApplication>
#include <QGuiApplication>
#include <QLoggingCategory>
#include <QSocketNotifier>
#include <QThread>
#include <wayland-client.h>

#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

Q_LOGGING_CATEGORY(lcWayland, "jot.wayland")

namespace jot {

namespace {

void registryGlobal(void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
    static_cast<WaylandIntegration *>(data)->onGlobal(registry, name, interface, version);
}
void registryRemove(void *, wl_registry *, uint32_t) {}
const wl_registry_listener kRegistryListener = {registryGlobal, registryRemove};

void sourceSend(void *data, ext_data_control_source_v1 *source, const char *mime, int32_t fd)
{
    static_cast<WaylandIntegration *>(data)->onSourceSend(source, mime, fd);
}
void sourceCancelled(void *data, ext_data_control_source_v1 *source)
{
    static_cast<WaylandIntegration *>(data)->onSourceCancelled(source);
}
const ext_data_control_source_v1_listener kSourceListener = {sourceSend, sourceCancelled};

// The device's offers are not needed — Jot only ever writes the clipboard — but
// every event needs a handler.
void deviceDataOffer(void *, ext_data_control_device_v1 *, ext_data_control_offer_v1 *offer)
{
    ext_data_control_offer_v1_destroy(offer);
}
void deviceSelection(void *, ext_data_control_device_v1 *, ext_data_control_offer_v1 *) {}
void deviceFinished(void *data, ext_data_control_device_v1 *device)
{
    static_cast<WaylandIntegration *>(data)->onDeviceFinished(device);
}
void devicePrimary(void *, ext_data_control_device_v1 *, ext_data_control_offer_v1 *) {}
const ext_data_control_device_v1_listener kDeviceListener = {deviceDataOffer, deviceSelection, deviceFinished, devicePrimary};

} // namespace

WaylandIntegration &WaylandIntegration::instance()
{
    static WaylandIntegration w;
    return w;
}

WaylandIntegration::~WaylandIntegration()
{
    shutdown();
}

bool WaylandIntegration::init()
{
    if (m_initialized) return m_display != nullptr;
    m_initialized = true;
    if (QGuiApplication::platformName() == "offscreen") return false;
    m_display = wl_display_connect(nullptr);
    if (!m_display) {
        qCWarning(lcWayland) << "not running on Wayland";
        return false;
    }
    m_registry = wl_display_get_registry(m_display);
    wl_registry_add_listener(m_registry, &kRegistryListener, this);
    wl_display_roundtrip(m_display);

    if (m_dataControl && m_seat) {
        m_device = ext_data_control_manager_v1_get_data_device(m_dataControl, m_seat);
        ext_data_control_device_v1_add_listener(m_device, &kDeviceListener, this);
    }
    if (m_fakeInput) {
        org_kde_kwin_fake_input_authenticate(m_fakeInput, "Jot", "Insert dictated text at the cursor");
    }
    wl_display_roundtrip(m_display);
    m_hasClipboardControl.store(m_device != nullptr);
    m_hasFakeInput.store(m_fakeInput != nullptr);
    qCInfo(lcWayland) << "clipboard control:" << hasClipboardControl() << "fake input:" << hasFakeInput();

    m_thread.setObjectName("jot-wayland");
    m_worker = new QObject;
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::started, m_worker, [this] { startNotifierOnThread(); });
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    if (auto *app = QCoreApplication::instance())
        connect(app, &QCoreApplication::aboutToQuit, this, &WaylandIntegration::shutdown);
    m_thread.start();
    return true;
}

void WaylandIntegration::shutdown()
{
    m_hasClipboardControl.store(false);
    m_hasFakeInput.store(false);
    if (m_thread.isRunning() && m_worker) {
        QMetaObject::invokeMethod(m_worker, [this] { cleanupOnThread(); }, Qt::BlockingQueuedConnection);
        m_worker = nullptr;
        m_thread.quit();
        m_thread.wait(1000);
    } else {
        cleanupOnThread();
    }
}

void WaylandIntegration::startNotifierOnThread()
{
    if (!m_display || !m_worker) return;
    m_notifier = new QSocketNotifier(wl_display_get_fd(m_display), QSocketNotifier::Read, m_worker);
    connect(m_notifier, &QSocketNotifier::activated, m_worker, [this] { dispatchOnThread(); });
    dispatchOnThread();
}

void WaylandIntegration::dispatchOnThread()
{
    if (!m_display) return;
    while (wl_display_prepare_read(m_display) != 0)
        wl_display_dispatch_pending(m_display);
    wl_display_flush(m_display);
    pollfd pfd{wl_display_get_fd(m_display), POLLIN, 0};
    if (::poll(&pfd, 1, 0) > 0) {
        if (wl_display_read_events(m_display) < 0) {
            qCWarning(lcWayland) << "Wayland display disconnected";
            if (m_notifier) m_notifier->setEnabled(false);
            m_hasClipboardControl.store(false);
            m_hasFakeInput.store(false);
            return;
        }
    } else {
        wl_display_cancel_read(m_display);
    }
    wl_display_dispatch_pending(m_display);
}

void WaylandIntegration::cleanupOnThread()
{
    if (m_notifier) {
        m_notifier->setEnabled(false);
        delete m_notifier;
        m_notifier = nullptr;
    }
    if (m_source) { ext_data_control_source_v1_destroy(m_source); m_source = nullptr; }
    if (m_device) { ext_data_control_device_v1_destroy(m_device); m_device = nullptr; }
    if (m_dataControl) { ext_data_control_manager_v1_destroy(m_dataControl); m_dataControl = nullptr; }
    if (m_fakeInput) { org_kde_kwin_fake_input_destroy(m_fakeInput); m_fakeInput = nullptr; }
    if (m_seat) { wl_seat_destroy(m_seat); m_seat = nullptr; }
    if (m_registry) { wl_registry_destroy(m_registry); m_registry = nullptr; }
    if (m_display) { wl_display_disconnect(m_display); m_display = nullptr; }
}

void WaylandIntegration::onGlobal(wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
    const QByteArray iface(interface);
    if (iface == ext_data_control_manager_v1_interface.name) {
        m_dataControl = static_cast<ext_data_control_manager_v1 *>(
            wl_registry_bind(registry, name, &ext_data_control_manager_v1_interface, std::min<uint32_t>(version, 1)));
    } else if (iface == wl_seat_interface.name && !m_seat) {
        m_seat = static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, std::min<uint32_t>(version, 5)));
    } else if (iface == org_kde_kwin_fake_input_interface.name) {
        if (version < 4) {
            qCWarning(lcWayland) << "fake input too old for keyboard events:" << version;
            return;
        }
        m_fakeInput = static_cast<org_kde_kwin_fake_input *>(
            wl_registry_bind(registry, name, &org_kde_kwin_fake_input_interface, std::min<uint32_t>(version, 5)));
    }
}

void WaylandIntegration::onDeviceFinished(ext_data_control_device_v1 *device)
{
    if (device == m_device) {
        m_device = nullptr;
        m_hasClipboardControl.store(false);
    }
    ext_data_control_device_v1_destroy(device);
}

void WaylandIntegration::onSourceSend(ext_data_control_source_v1 *source, const char *, int fd)
{
    if (source != m_source || m_clipboardBytes.isEmpty()) {
        ::close(fd);
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    const char *p = m_clipboardBytes.constData();
    qsizetype left = m_clipboardBytes.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, size_t(left));
        if (n > 0) { p += n; left -= n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) break;
        ::close(fd);
        return;
    }
    if (left == 0) {
        ::close(fd);
        return;
    }
    // Remainder didn't fit in the pipe buffer: finish on a short worker thread.
    const QByteArray rem(p, left);
    QThread *writer = QThread::create([rem, fd] {
        const char *rp = rem.constData();
        qsizetype rleft = rem.size();
        int waitedMs = 0;
        while (rleft > 0 && waitedMs < 1000) {
            const ssize_t n = ::write(fd, rp, size_t(rleft));
            if (n > 0) { rp += n; rleft -= n; continue; }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno != EAGAIN) break;
            pollfd pfd{fd, POLLOUT, 0};
            ::poll(&pfd, 1, 50);
            waitedMs += 50;
        }
        ::close(fd);
    });
    connect(writer, &QThread::finished, writer, &QObject::deleteLater);
    writer->start();
}

void WaylandIntegration::onSourceCancelled(ext_data_control_source_v1 *source)
{
    if (source == m_source) m_source = nullptr;
    ext_data_control_source_v1_destroy(source);
}

bool WaylandIntegration::setClipboard(const QString &text)
{
    if (!hasClipboardControl() || !m_worker) return false;
    QMetaObject::invokeMethod(m_worker, [this, bytes = text.toUtf8()] { setClipboardOnThread(bytes); }, Qt::QueuedConnection);
    return true;
}

void WaylandIntegration::setClipboardOnThread(const QByteArray &bytes)
{
    if (!m_display || !m_dataControl || !m_device) return;
    if (m_source) {
        ext_data_control_source_v1_destroy(m_source);
        m_source = nullptr;
    }
    m_clipboardBytes = bytes;
    m_source = ext_data_control_manager_v1_create_data_source(m_dataControl);
    ext_data_control_source_v1_add_listener(m_source, &kSourceListener, this);
    for (const char *mime : {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT"})
        ext_data_control_source_v1_offer(m_source, mime);
    ext_data_control_device_v1_set_selection(m_device, m_source);
    wl_display_flush(m_display);
}

bool WaylandIntegration::sendChord(const QList<int> &keys)
{
    if (!hasFakeInput() || !m_worker) return false;
    QMetaObject::invokeMethod(m_worker, [this, keys] { sendChordOnThread(keys); }, Qt::QueuedConnection);
    return true;
}

void WaylandIntegration::sendChordOnThread(const QList<int> &keys)
{
    if (!m_display || !m_fakeInput) return;
    for (int k : keys) org_kde_kwin_fake_input_keyboard_key(m_fakeInput, uint32_t(k), 1);
    wl_display_flush(m_display);
    QThread::msleep(12);
    for (auto it = keys.rbegin(); it != keys.rend(); ++it) org_kde_kwin_fake_input_keyboard_key(m_fakeInput, uint32_t(*it), 0);
    wl_display_flush(m_display);
}

} // namespace jot
