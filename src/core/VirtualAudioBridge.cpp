#include "VirtualAudioBridge.h"
#include "DeviceMappedDax.h"
#include "AppSettings.h"
#include "LogManager.h"
#ifdef HAVE_PIPEWIRE
#include "PipeWireAudioBridge.h"
#endif

#include <QDateTime>
#include <QTimer>

#ifdef Q_OS_MAC
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#endif
#include <cmath>
#include <algorithm>

namespace AetherSDR {

namespace {

constexpr uint32_t kSamplesPerStereoFrame = 2;
constexpr uint32_t kRxTargetBacklogFrames = 960;   // ~40 ms @ 24 kHz
constexpr uint32_t kRxMaxBacklogFrames = 4800;     // ~200 ms @ 24 kHz
constexpr uint32_t kRxTargetBacklogSamples = kRxTargetBacklogFrames * kSamplesPerStereoFrame;
constexpr uint32_t kRxMaxBacklogSamples = kRxMaxBacklogFrames * kSamplesPerStereoFrame;

double samplesToMs(uint32_t samples)
{
    return static_cast<double>(samples) * 1000.0 / (24000.0 * kSamplesPerStereoFrame);
}

double samplesToMs(uint64_t samples)
{
    return static_cast<double>(samples) * 1000.0 / (24000.0 * kSamplesPerStereoFrame);
}

} // namespace

// ── Backend selection ───────────────────────────────────────────────────────

QString VirtualAudioBridge::backendName(Backend b)
{
    return b == Backend::DeviceMapped ? QStringLiteral("DeviceMapped")
                                      : QStringLiteral("Native");
}

VirtualAudioBridge::Backend VirtualAudioBridge::backendFromName(const QString& name,
                                                                Backend fallback)
{
    if (name.compare(QLatin1String("DeviceMapped"), Qt::CaseInsensitive) == 0) {
        return Backend::DeviceMapped;
    }
    if (name.compare(QLatin1String("Native"), Qt::CaseInsensitive) == 0) {
        return Backend::Native;
    }
    return fallback;
}

bool VirtualAudioBridge::nativeBackendAvailable()
{
#if defined(Q_OS_MAC) || defined(HAVE_PIPEWIRE)
    return true;
#else
    return false;   // Windows: no signed WDM driver (see docs/windows-dax.md)
#endif
}

VirtualAudioBridge::Backend VirtualAudioBridge::defaultBackend()
{
    return nativeBackendAvailable() ? Backend::Native : Backend::DeviceMapped;
}

VirtualAudioBridge::Backend VirtualAudioBridge::configuredBackend()
{
    const QString v = AppSettings::instance()
                          .value(backendSettingKey(), backendName(defaultBackend()))
                          .toString();
    const Backend b = backendFromName(v, defaultBackend());
    if (b == Backend::Native && !nativeBackendAvailable()) {
        return Backend::DeviceMapped;
    }
    return b;
}

VirtualAudioBridge::VirtualAudioBridge(QObject* parent)
    : VirtualAudioBridge(configuredBackend(), parent)
{}

VirtualAudioBridge::VirtualAudioBridge(Backend backend, QObject* parent)
    : QObject(parent)
    , m_backend(backend)
{
    if (m_backend == Backend::Native && !nativeBackendAvailable()) {
        m_backend = Backend::DeviceMapped;
    }
}

VirtualAudioBridge::~VirtualAudioBridge()
{
    close();
}

QString VirtualAudioBridge::shmName(int channel)
{
    return QStringLiteral("/aethersdr-dax-%1").arg(channel);
}

void VirtualAudioBridge::setGain(float g)
{
    m_gain = std::clamp(g, 0.0f, 1.0f);
    if (m_mapped) {
        m_mapped->setGain(m_gain);
    }
#ifdef HAVE_PIPEWIRE
    if (m_pipewire) {
        m_pipewire->setGain(m_gain);
    }
#endif
}

void VirtualAudioBridge::setChannelGain(int channel, float g)
{
    if (channel < 1 || channel > NUM_CHANNELS) {
        return;
    }
    const float clamped = std::clamp(g, 0.0f, 1.0f);
    m_channelGain[channel - 1].store(clamped, std::memory_order_relaxed);
    if (m_mapped) {
        m_mapped->setChannelGain(channel, clamped);   // ignores channels it lacks
    }
#ifdef HAVE_PIPEWIRE
    if (m_pipewire) {
        m_pipewire->setChannelGain(channel, clamped);
    }
#endif
}

void VirtualAudioBridge::setTxGain(float g)
{
    m_txGain = std::clamp(g, 0.0f, 1.0f);
    if (m_mapped) {
        m_mapped->setTxGain(m_txGain);
    }
#ifdef HAVE_PIPEWIRE
    if (m_pipewire) {
        m_pipewire->setTxGain(m_txGain);
    }
#endif
}

void VirtualAudioBridge::reloadDeviceMapping()
{
    if (m_mapped) {
        m_mapped->reloadDeviceMapping();
    }
}

bool VirtualAudioBridge::open(int activeChannels, bool receiveOnly)
{
    if (m_open.load(std::memory_order_acquire)) return true;
    m_lastError.clear();
    m_receiveOnly = receiveOnly;

    if (m_backend == Backend::DeviceMapped) {
        return openDelegate(activeChannels, receiveOnly);
    }
#if defined(Q_OS_MAC)
    return openSharedMemory(activeChannels, receiveOnly);
#elif defined(HAVE_PIPEWIRE)
    return openDelegate(activeChannels, receiveOnly);
#else
    Q_UNUSED(activeChannels);
    m_lastError = QStringLiteral("No native DAX driver on this platform.");
    return false;
#endif
}

bool VirtualAudioBridge::openDelegate(int activeChannels, bool receiveOnly)
{
    if (m_backend == Backend::DeviceMapped) {
        Q_UNUSED(activeChannels);   // the device mapping decides which channels exist
        m_mapped = std::make_unique<DeviceMappedDax>();
        connect(m_mapped.get(), &DeviceMappedDax::txAudioReady,
                this, &VirtualAudioBridge::txAudioReady);
        connect(m_mapped.get(), &DeviceMappedDax::daxRxLevel,
                this, &VirtualAudioBridge::daxRxLevel);
        connect(m_mapped.get(), &DeviceMappedDax::daxTxLevel,
                this, &VirtualAudioBridge::daxTxLevel);
        for (int ch = 1; ch <= DeviceMappedDax::NUM_CHANNELS; ++ch) {
            m_mapped->setChannelGain(ch, m_channelGain[ch - 1].load(std::memory_order_relaxed));
        }
        m_mapped->setTxGain(m_txGain);
        if (!m_mapped->open(receiveOnly)) {
            m_lastError = m_mapped->lastError();
            m_mapped.reset();
            return false;
        }
        m_lastError = m_mapped->lastError();   // partial-open warnings, if any
        m_open.store(true, std::memory_order_release);
        qCInfo(lcDax) << "VirtualAudioBridge: using device-mapped DAX backend";
        return true;
    }

#ifdef HAVE_PIPEWIRE
    // Linux Native: behaviour is exactly PipeWireAudioBridge's.
    m_pipewire = new PipeWireAudioBridge(this);
    connect(m_pipewire, &PipeWireAudioBridge::txAudioReady,
            this, &VirtualAudioBridge::txAudioReady);
    connect(m_pipewire, &PipeWireAudioBridge::daxRxLevel,
            this, &VirtualAudioBridge::daxRxLevel);
    connect(m_pipewire, &PipeWireAudioBridge::daxTxLevel,
            this, &VirtualAudioBridge::daxTxLevel);
    for (int ch = 1; ch <= NUM_CHANNELS; ++ch) {
        m_pipewire->setChannelGain(ch, m_channelGain[ch - 1].load(std::memory_order_relaxed));
    }
    m_pipewire->setTxGain(m_txGain);
    if (!m_pipewire->open(activeChannels, receiveOnly)) {
        m_lastError = QStringLiteral("Could not create the PulseAudio/PipeWire DAX devices "
                                     "(is pactl installed?).");
        delete m_pipewire;
        m_pipewire = nullptr;
        return false;
    }
    m_open.store(true, std::memory_order_release);
    return true;
#else
    Q_UNUSED(activeChannels);
    Q_UNUSED(receiveOnly);
    return false;
#endif
}

#ifdef Q_OS_MAC
static bool openShmSegment(const char* name, int& fd, DaxShmBlock*& block)
{
    // Try to open existing segment first (HAL plugin may already have it mapped).
    fd = shm_open(name, O_RDWR, 0666);
    if (fd < 0) {
        // Does not exist yet — create it.
        fd = shm_open(name, O_CREAT | O_RDWR, 0666);
        if (fd < 0) {
            qCWarning(lcDax) << "VirtualAudioBridge: shm_open failed for" << name;
            return false;
        }
        if (ftruncate(fd, sizeof(DaxShmBlock)) != 0) {
            qCWarning(lcDax) << "VirtualAudioBridge: ftruncate failed for" << name;
            ::close(fd);
            fd = -1;
            return false;
        }
    }
    // else: segment already exists — reuse it so the HAL plugin's existing
    // mmap stays valid.  If a previous run died between shm_open(O_CREAT)
    // and ftruncate() the object is still 0 bytes; mapping and writing it
    // would SIGBUS, so size it now.
    struct stat st{};
    if (fstat(fd, &st) != 0) {
        qCWarning(lcDax) << "VirtualAudioBridge: fstat failed for" << name;
        ::close(fd);
        fd = -1;
        return false;
    }
    if (st.st_size < static_cast<off_t>(sizeof(DaxShmBlock))
        && ftruncate(fd, sizeof(DaxShmBlock)) != 0) {
        qCWarning(lcDax) << "VirtualAudioBridge: shm segment" << name
                         << "is too small (" << st.st_size << "bytes) and cannot be resized";
        ::close(fd);
        fd = -1;
        return false;
    }

    void* ptr = mmap(nullptr, sizeof(DaxShmBlock), PROT_READ | PROT_WRITE,
                     MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        qCWarning(lcDax) << "VirtualAudioBridge: mmap failed for" << name;
        ::close(fd);
        fd = -1;
        return false;
    }

    // Re-initialize the header fields (resets write/read positions).
    auto* b = static_cast<DaxShmBlock*>(ptr);
    b->writePos.store(0, std::memory_order_relaxed);
    b->readPos.store(0, std::memory_order_relaxed);
    b->sampleRate = 24000;
    b->channels = 2;
    // The reader re-announces its protocol on its next IO cycle.
    b->reserved[0] = 0;
    block = b;
    return true;
}

bool VirtualAudioBridge::openSharedMemory(int activeChannels, bool receiveOnly)
{
    // Open only as many RX shm segments as the radio has slices (the device
    // list follows the radio — product decision, #4854). open() is reached
    // from MainWindow::startDax(), which runs on a 3 s post-connect timer, so
    // RadioModel::maxSlices() is already known and passed in here. NUM_CHANNELS
    // stays the compile-time array bound; only this open loop is bounded.
    // Growing/shrinking the opened set on a later slice-count change is a
    // follow-up (see issue #4935).
    m_activeChannels = std::clamp(activeChannels, 1, NUM_CHANNELS);
    for (int i = 0; i < m_activeChannels; ++i) {
        int ch = i + 1;
        QByteArray name = shmName(ch).toUtf8();

        if (!openShmSegment(name.constData(), m_shmFds[i], m_blocks[i])) {
            close();
            return false;
        }
        m_blocks[i]->active = 1;
    }

    if (!receiveOnly) {
        // Open TX shared memory segment
        if (!openShmSegment("/aethersdr-dax-tx", m_txShmFd, m_txBlock)) {
            close();
            return false;
        }
        m_txBlock->active = 0;  // HAL plugin sets this to 1 when apps write

        // Poll TX shared memory for incoming audio.
        // Use a short interval and fixed-size reads so TX stays close to real-time.
        m_txPollTimer = new QTimer(this);
        m_txPollTimer->setInterval(2);
        // Coarse timers are coalesced by macOS when the app is not frontmost
        // (observed 40+ ms ticks during DAX TX); ask for the precise kind.
        m_txPollTimer->setTimerType(Qt::PreciseTimer);
        connect(m_txPollTimer, &QTimer::timeout, this, [this]() {
            static int pollNum = 0;
            ++pollNum;

            // Diagnostic: log shm state every second regardless of data
            if (m_txBlock && pollNum % 500 == 0) {
                uint32_t wp = m_txBlock->writePos.load(std::memory_order_relaxed);
                uint32_t rp = m_txBlock->readPos.load(std::memory_order_relaxed);
                qCDebug(lcDax) << "TX shm poll#" << pollNum
                         << "wp=" << wp << "rp=" << rp
                         << "avail=" << (wp - rp) << "active=" << m_txBlock->active;
            }

            // Drain EVERYTHING available each tick, in small chunks.  A
            // per-tick cap (formerly 8 x 128 frames = 43 ms) meant any tick
            // interval above ~43 ms consumed audio slower than the device
            // produced it: the backlog grew until the stall guard in
            // readTxAudio() dropped it, every few hundred ms, in the middle
            // of the transmission (FLEX-6700 fw 4.1.5, OFDM data did not
            // decode).  The bound below (~1.4 s) only stops a pathological loop.
            constexpr int FRAMES_PER_READ = 128;     // ~5.3ms @ 24kHz
            constexpr int MAX_CHUNKS_PER_TICK = 256;
            for (int i = 0; i < MAX_CHUNKS_PER_TICK; ++i) {
                const TxCoordinator::Context context = m_txContext;
                QByteArray audio = readTxAudio(FRAMES_PER_READ);
                if (audio.isEmpty()) break;

                static int txPollCount = 0;
                ++txPollCount;
                if (txPollCount <= 10 || txPollCount % 200 == 0)
                    qCDebug(lcDax) << "VirtualAudioBridge: TX audio from shm, bytes=" << audio.size()
                             << "(chunk #" << txPollCount << ")"
                             << "wp=" << m_txBlock->writePos.load(std::memory_order_relaxed)
                             << "active=" << m_txBlock->active;
                emit txAudioReady(audio, context);
            }
        });
        m_txPollTimer->start();
    }

    m_open.store(true, std::memory_order_release);
    qCInfo(lcDax) << "VirtualAudioBridge: opened" << m_activeChannels << "RX shared memory segments, TX:" << !receiveOnly;
    return true;
}

void VirtualAudioBridge::setSharedMemoryTxContext(const TxCoordinator::Context& context)
{
    if (!context.permitsDispatch(TxCoordinator::monotonicMs()) || m_txContext.sameContext(context)) {
        return;
    }
    // Establish the boundary at the configured shared endpoint. Samples that
    // preceded this intent must not acquire its authority when the poll runs.
    if (m_txBlock) {
        m_txBlock->readPos.store(m_txBlock->writePos.load(std::memory_order_acquire),
                                 std::memory_order_release);
    }
    m_txContext = context;
}
#endif // Q_OS_MAC

void VirtualAudioBridge::setTxContext(const TxCoordinator::Context& context)
{
    if (m_mapped) {
        m_mapped->setTxContext(context);
        return;
    }
#ifdef HAVE_PIPEWIRE
    if (m_pipewire) {
        m_pipewire->setTxContext(context);
        return;
    }
#endif
#ifdef Q_OS_MAC
    setSharedMemoryTxContext(context);
#else
    Q_UNUSED(context);
#endif
}

void VirtualAudioBridge::close()
{
    // Stop the feedDaxAudio fast path before the delegates go away.
    m_open.store(false, std::memory_order_release);
    if (m_mapped) {
        m_mapped->close();
        m_mapped.reset();
    }
#ifdef HAVE_PIPEWIRE
    if (m_pipewire) {
        m_pipewire->close();
        delete m_pipewire;
        m_pipewire = nullptr;
    }
#endif
    closeSharedMemory();
}

void VirtualAudioBridge::closeSharedMemory()
{
    m_txContext = {};
    if (m_silenceTimer) {
        m_silenceTimer->stop();
        delete m_silenceTimer;
        m_silenceTimer = nullptr;
    }
    m_transmitting.store(false, std::memory_order_release);

    if (m_txPollTimer) {
        m_txPollTimer->stop();
        delete m_txPollTimer;
        m_txPollTimer = nullptr;
    }

#ifdef Q_OS_MAC
    for (int i = 0; i < NUM_CHANNELS; ++i) {
        if (m_blocks[i]) {
            m_blocks[i]->active = 0;
            munmap(m_blocks[i], sizeof(DaxShmBlock));
            m_blocks[i] = nullptr;
        }
        if (m_shmFds[i] >= 0) {
            ::close(m_shmFds[i]);
            m_shmFds[i] = -1;
        }
    }

    if (m_txBlock) {
        munmap(m_txBlock, sizeof(DaxShmBlock));
        m_txBlock = nullptr;
    }
    if (m_txShmFd >= 0) {
        ::close(m_txShmFd);
        m_txShmFd = -1;
    }
#endif

    m_open.store(false, std::memory_order_release);
}

void VirtualAudioBridge::setTransmitting(bool tx)
{
    if (m_receiveOnly) { return; }
    if (m_mapped) {
        m_mapped->setTransmitting(tx);
        return;
    }
#ifdef HAVE_PIPEWIRE
    if (m_pipewire) {
        m_pipewire->setTransmitting(tx);
        return;
    }
#endif
    m_transmitting.store(tx, std::memory_order_release);

    if (tx) {
        // Start a timer that feeds silence into all RX shared memory channels
        // at ~20 ms intervals (~480 stereo samples per tick @ 24 kHz).
        // This keeps the HAL plugin's ring buffer advancing so CoreAudio and
        // WSJT-X/VARA don't see a stalled audio source.
        if (!m_silenceTimer) {
            m_silenceTimer = new QTimer(this);
            m_silenceTimer->setInterval(20);
            connect(m_silenceTimer, &QTimer::timeout,
                    this, &VirtualAudioBridge::feedSilenceToAllChannels);
        }
        m_silenceElapsed.start();
        m_silenceFramesWritten = 0;
        m_silenceTimer->start();
    }
    // NOTE: we do NOT stop the silence timer on TX→RX here.
    // The radio hasn't resumed DAX RX audio yet at this point — the
    // interlock is still transitioning (UNKEY_REQUESTED → READY).
    // The timer self-stops on its next tick in feedSilenceToAllChannels()
    // once m_lastAudioMs indicates real audio has arrived.
}

void VirtualAudioBridge::feedSilenceToAllChannels()
{
    if (!m_open.load(std::memory_order_acquire)) return;

    // Self-stop: if real DAX RX audio arrived in the last 50 ms, the radio
    // has resumed sending — drop the silence fill and snap each channel's
    // read position to the writer so the modem hears real audio immediately
    // (otherwise the HAL plugin would drain ~TX-duration of accumulated
    // silence first).  This logic used to live in feedDaxAudio() but had to
    // move here so the audio fast path can run on PanadapterStream's network
    // thread under Qt::DirectConnection without touching QTimer (QTimer is
    // thread-affine to the GUI thread).
    const qint64 nowMs  = QDateTime::currentMSecsSinceEpoch();
    const qint64 lastMs = m_lastAudioMs.load(std::memory_order_relaxed);
    if (lastMs != 0 && (nowMs - lastMs) < 50) {
        m_silenceTimer->stop();
        m_transmitting.store(false, std::memory_order_release);
        for (int i = 0; i < NUM_CHANNELS; ++i) {
            if (m_blocks[i] && m_blocks[i]->active) {
                const uint32_t wp = m_blocks[i]->writePos.load(std::memory_order_acquire);
                m_blocks[i]->readPos.store(wp, std::memory_order_release);
            }
        }
        return;
    }

    // Feed silence in whole stereo frames, tracking the total owed since TX
    // started so QTimer jitter causes no cumulative drift.  Writing an odd
    // sample count (the per-tick elapsed*48000 truncation) shifted every
    // later frame by one sample, swapping L/R for the HAL plug-in readers.
    const qint64 framesDue = m_silenceElapsed.nsecsElapsed() * 24000LL / 1000000000LL;
    const qint64 frames = std::min<qint64>(framesDue - m_silenceFramesWritten,
                                           DaxShmBlock::RING_SIZE / 2);
    m_silenceFramesWritten = framesDue;
    if (frames <= 0) return;
    const int silenceSamples = static_cast<int>(frames) * 2;

    for (int i = 0; i < NUM_CHANNELS; ++i) {
        auto* block = m_blocks[i];
        if (!block || !block->active) continue;
        uint32_t wp = block->writePos.load(std::memory_order_relaxed);
        for (int s = 0; s < silenceSamples; ++s) {
            block->ringBuffer[wp % DaxShmBlock::RING_SIZE] = 0.0f;
            ++wp;
        }
        block->writePos.store(wp, std::memory_order_release);
    }
}

void VirtualAudioBridge::resetRxChannel(int channel)
{
    if (channel < 1 || channel > NUM_CHANNELS) { return; }
#ifdef HAVE_PIPEWIRE
    if (m_pipewire) {
        m_pipewire->resetRxChannel(channel);   // emits its own level, forwarded
        return;
    }
#endif
    DaxShmBlock* block = m_blocks[channel-1];
    if (block) {
        block->readPos.store(block->writePos.load(std::memory_order_acquire),std::memory_order_release);
    }
    emit daxRxLevel(channel,0);
}

void VirtualAudioBridge::feedDaxAudio(int channel, const QByteArray& pcm)
{
    if (!m_open.load(std::memory_order_acquire)) { return; }
    // This slot may run on PanadapterStream's network thread via
    // Qt::DirectConnection — keep it lock-free and free of Qt-thread-affine
    // calls.  The silence-timer stop and ring-buffer readPos snap that used
    // to live here have moved to feedSilenceToAllChannels (GUI-thread tick),
    // which observes m_lastAudioMs to decide when to self-stop.
    if (channel < 1 || channel > NUM_CHANNELS) return;

    // Delegating backends. The delegates are thread-affine to this object's
    // thread, so a bridge that is not on the Native shm backend must be fed
    // through a queued (or same-thread) connection — which is what a
    // connect() with the bridge as context object gives.
    if (m_mapped) {
        m_mapped->feedDaxAudio(channel, pcm);   // ignores channels it lacks
        return;
    }
#ifdef HAVE_PIPEWIRE
    if (m_pipewire) {
        m_pipewire->feedDaxAudio(channel, pcm);
        return;
    }
#endif

    auto* block = m_blocks[channel - 1];
    if (!block) return;

    // Note "real audio just arrived" so the GUI-thread silence timer can
    // stop itself on its next tick.  No locks, no Qt API touched here.
    m_lastAudioMs.store(QDateTime::currentMSecsSinceEpoch(),
                        std::memory_order_relaxed);

    // Input: float32 stereo PCM @ 24 kHz from the radio (native DAX rate).
    //        After the float32 migration (502b934, b0c49d7), both PCC_IF_NARROW
    //        and PCC_IF_NARROW_REDUCED emit float32 stereo from PanadapterStream.
    // Output: float32 stereo @ 24 kHz into the ring buffer — direct 1:1 copy.
    // HAL plugin also runs at 24 kHz, so no resampling needed.
    const auto* samples = reinterpret_cast<const float*>(pcm.constData());
    // Whole stereo frames only: a stray odd sample would shift every later
    // frame in the ring by one and swap L/R for the HAL plug-in readers.
    const int numSamples = (pcm.size() / static_cast<int>(sizeof(float))) & ~1;  // L,R,L,R,...

    const float chGain = m_channelGain[channel - 1].load(std::memory_order_relaxed);
    auto& stats = m_rxTiming[channel - 1];
    if (!stats.windowElapsed.isValid())
        stats.windowElapsed.start();

    uint32_t wp = block->writePos.load(std::memory_order_relaxed);

    for (int i = 0; i < numSamples; ++i) {
        block->ringBuffer[wp % DaxShmBlock::RING_SIZE] = samples[i] * chGain;
        ++wp;
    }

    block->writePos.store(wp, std::memory_order_release);
    stats.writtenSamples += static_cast<uint64_t>(numSamples);

    // A per-client-cursor HAL plug-in never advances readPos (it is only our
    // resync marker there) and bounds each client's latency itself, so
    // "writePos - readPos" is not a backlog: clamping it would move the marker
    // on every write and make every client skip audio.
    const bool clientCursors =
        block->reserved[0] == DaxShmBlock::kReaderProtocolClientCursors;

    uint32_t currentRp = block->readPos.load(std::memory_order_acquire);
    uint32_t backlogSamples = wp - currentRp;
    stats.peakBacklogSamples = std::max(stats.peakBacklogSamples, backlogSamples);

    if (!clientCursors && backlogSamples > DaxShmBlock::RING_SIZE)
        ++stats.overrunEvents;

    if (!clientCursors && backlogSamples > kRxMaxBacklogSamples) {
        const uint32_t newRp = wp - kRxTargetBacklogSamples;
        if (newRp > currentRp) {
            const uint32_t trimmedSamples = newRp - currentRp;
            block->readPos.store(newRp, std::memory_order_release);
            currentRp = newRp;
            backlogSamples = wp - currentRp;

            stats.trimmedSamples += trimmedSamples;
            ++stats.trimEvents;

            if (lcDax().isInfoEnabled()) {
                qCInfo(lcDax).noquote()
                    << QStringLiteral("DAX RX ch %1 live-edge clamp: backlog_ms=%2 -> %3 trimmed_ms=%4")
                          .arg(channel)
                          .arg(samplesToMs(backlogSamples + trimmedSamples), 0, 'f', 1)
                          .arg(samplesToMs(backlogSamples), 0, 'f', 1)
                          .arg(samplesToMs(trimmedSamples), 0, 'f', 1);
            }
        }
    }

    logRxTimingSummary(channel, block, stats);

    // RX level meter (every ~100ms)
    static int meterCount[NUM_CHANNELS]{};
    if (++meterCount[channel - 1] % 10 == 0) {
        float sum = 0;
        for (int i = 0; i < numSamples; i += 2)
            sum += samples[i] * samples[i];
        float rms = std::sqrt(sum / std::max(1, numSamples / 2));
        emit daxRxLevel(channel, rms);
    }
}

void VirtualAudioBridge::logRxTimingSummary(int channel, DaxShmBlock* block, RxTimingStats& stats)
{
    if (!stats.windowElapsed.isValid() || !lcDax().isDebugEnabled())
        return;

    const qint64 elapsedMs = stats.windowElapsed.elapsed();
    if (elapsedMs < 1000)
        return;

    const uint32_t rp = block->readPos.load(std::memory_order_acquire);
    const uint32_t wp = block->writePos.load(std::memory_order_acquire);
    const uint32_t backlogSamples = wp - rp;

    qCDebug(lcDax).noquote()
        << QStringLiteral("DAX RX ch %1 summary: interval_ms=%2 written_ms=%3 backlog_ms=%4 peak_backlog_ms=%5 trim_events=%6 trimmed_ms=%7 overruns=%8")
              .arg(channel)
              .arg(elapsedMs)
              .arg(samplesToMs(stats.writtenSamples), 0, 'f', 1)
              .arg(samplesToMs(backlogSamples), 0, 'f', 1)
              .arg(samplesToMs(stats.peakBacklogSamples), 0, 'f', 1)
              .arg(stats.trimEvents)
              .arg(samplesToMs(stats.trimmedSamples), 0, 'f', 1)
              .arg(stats.overrunEvents);

    stats.windowElapsed.restart();
    stats.writtenSamples = 0;
    stats.trimmedSamples = 0;
    stats.trimEvents = 0;
    stats.overrunEvents = 0;
    stats.peakBacklogSamples = backlogSamples;
}

QByteArray VirtualAudioBridge::readTxAudio(int maxFrames)
{
    if (!m_txBlock || !m_txBlock->active) return {};

    uint32_t rp = m_txBlock->readPos.load(std::memory_order_acquire);
    uint32_t wp = m_txBlock->writePos.load(std::memory_order_acquire);

    uint32_t available = wp - rp;
    if (available == 0) return {};

    // If writer has lapped the reader, skip ahead to avoid stale data.
    if (available > DaxShmBlock::RING_SIZE) {
        rp = wp - DaxShmBlock::RING_SIZE / 2;  // jump to recent data
        available = wp - rp;
    }

    // Stall guard: if the reader fell far behind (the poll timer runs on
    // the GUI thread), drop the stale backlog once and resume near the
    // writer head.  The bound must sit well above ordinary timer jitter:
    // at 32 ms every waterfall repaint that delayed the 2 ms poll cut
    // audio out of the middle of a transmission - harmless for a tone,
    // fatal for OFDM/PSK data (each cut is a timing jump the receiver
    // cannot follow; measured on a FLEX-6700, fw 4.1.5).  The reader drains
    // everything available every tick, so latency does not accumulate
    // below this bound.
    constexpr uint32_t TARGET_BACKLOG_SAMPLES = 960 * 2;   // 960 frames = 40 ms
    constexpr uint32_t MAX_BACKLOG_SAMPLES = 6000 * 2;     // 6000 frames = 250 ms
    if (available > MAX_BACKLOG_SAMPLES) {
        const uint32_t dropped = (available - TARGET_BACKLOG_SAMPLES) / 2;
        rp = wp - TARGET_BACKLOG_SAMPLES;
        available = wp - rp;
        qCWarning(lcDax) << "VirtualAudioBridge: TX reader stalled, dropped"
                         << dropped << "frames of stale DAX TX audio";
    }

    uint32_t totalSamples = available;

    if (maxFrames > 0)
        totalSamples = std::min(totalSamples, static_cast<uint32_t>(maxFrames * 2));

    QByteArray result(static_cast<int>(totalSamples * sizeof(float)), Qt::Uninitialized);
    auto* dst = reinterpret_cast<float*>(result.data());

    for (uint32_t i = 0; i < totalSamples; ++i) {
        dst[i] = m_txBlock->ringBuffer[rp % DaxShmBlock::RING_SIZE];
        ++rp;
    }

    m_txBlock->readPos.store(rp, std::memory_order_release);

    // Apply TX gain
    if (m_txGain != 1.0f) {
        for (uint32_t i = 0; i < totalSamples; ++i)
            dst[i] *= m_txGain;
    }

    // TX level meter
    static int txMeterCount = 0;
    if (++txMeterCount % 10 == 0 && totalSamples > 0) {
        float sum = 0;
        for (uint32_t i = 0; i < totalSamples; i += 2)
            sum += dst[i] * dst[i];
        emit daxTxLevel(std::sqrt(sum / std::max(1u, totalSamples / 2)));
    }

    return result;
}

} // namespace AetherSDR
