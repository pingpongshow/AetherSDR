#pragma once
#include "TxCoordinator.h"

#include <QObject>
#include <QByteArray>
#include <QElapsedTimer>
#include <atomic>
#include <algorithm>
#include <cstdint>
#include <memory>

#include <QString>

class QTimer;

namespace AetherSDR {

// Shared memory layout for one DAX audio channel.
// Used by both AetherSDR (writer) and the HAL plugin (reader).
// Sample rate matches FLEX-8600 fw v1.4.0.0 native DAX rate: 24 kHz stereo.
struct DaxShmBlock {
    std::atomic<uint32_t> writePos{0};
    std::atomic<uint32_t> readPos{0};
    uint32_t sampleRate{24000};
    uint32_t channels{2};           // stereo
    uint32_t active{0};             // 1 = AetherSDR is feeding data
    // reserved[0]: reader protocol, written by the HAL plug-in on RX segments.
    //   0 = legacy single reader that consumes through readPos
    //   1 = per-client cursors (one per CoreAudio client, so two apps can
    //       share a DAX channel); readPos is then only our resync marker
    uint32_t reserved[3]{};
    static constexpr uint32_t kReaderProtocolClientCursors = 1;
    // Ring buffer: 2 seconds @ 24kHz stereo = 96000 float samples
    static constexpr uint32_t RING_SIZE = 24000 * 2 * 2;
    float ringBuffer[RING_SIZE]{};
};

class DeviceMappedDax;
class PipeWireAudioBridge;

// Platform DAX audio bridge.
//
// Two backends, chosen from AppSettings "DaxBackend" when constructed:
//
//  Native        macOS: POSIX shared memory → bundled CoreAudio HAL plug-in.
//                  Creates up to 8 RX segments (/aethersdr-dax-1 … -8) for
//                  radio → apps and 1 TX segment (/aethersdr-dax-tx) for
//                  apps → radio.
//                Linux (HAVE_PIPEWIRE): delegates to PipeWireAudioBridge.
//                Windows: not available (no signed WDM driver).
//  DeviceMapped  DeviceMappedDax: DAX RX 1–4 played to user-selected output
//                  devices, DAX TX captured from a user-selected input device
//                  (VB-Cable, VAC, Voicemeeter, BlackHole, Loopback …).
//
// Default: Native where it exists, DeviceMapped elsewhere.
//
// Public API and data formats are the same for every backend:
//   feedDaxAudio(): float32 stereo interleaved, 24 kHz
//   txAudioReady(): float32 stereo interleaved, 24 kHz, stamped with the TX
//                   context last set through setTxContext()
class VirtualAudioBridge : public QObject {
    Q_OBJECT

public:
    static constexpr int NUM_CHANNELS = 8;

    enum class Backend { Native, DeviceMapped };

    // AppSettings key and values: DaxBackend = "Native" | "DeviceMapped".
    static QString backendSettingKey() { return QStringLiteral("DaxBackend"); }
    static QString backendName(Backend b);
    static Backend backendFromName(const QString& name, Backend fallback);
    static bool nativeBackendAvailable();
    static Backend defaultBackend();
    // Backend the next bridge will use (setting, else platform default;
    // Native is coerced to DeviceMapped where it is unavailable).
    static Backend configuredBackend();

    explicit VirtualAudioBridge(QObject* parent = nullptr);   // configuredBackend()
    VirtualAudioBridge(Backend backend, QObject* parent);
    ~VirtualAudioBridge() override;

    Backend backend() const { return m_backend; }
    // Human-readable reason the last open() failed or partially failed.
    QString lastError() const { return m_lastError; }
    // Non-null only for the DeviceMapped backend while open.
    DeviceMappedDax* deviceMapped() const { return m_mapped.get(); }

    // activeChannels = how many RX shm segments to actually open (the radio's
    // slice capacity, RadioModel::maxSlices()). Clamped to [1, NUM_CHANNELS].
    // NUM_CHANNELS stays the compile-time array bound; this only bounds the
    // open loop so the device list follows the radio (#4854). Dynamic resize
    // after connect is a follow-up (issue #4935).
    // receiveOnly opens no TX endpoint and never polls application TX audio.
    bool open(int activeChannels = NUM_CHANNELS, bool receiveOnly = false);
    bool isReceiveOnly() const { return m_receiveOnly; }
    void close();
    bool isOpen() const { return m_open.load(std::memory_order_acquire); }

    // DAX output gain (0.0–1.0). Default 0.25 (≈ -12 dB) to avoid
    // overloading digital-mode software like WSJT-X.
    void setGain(float g);
    void setChannelGain(int channel, float g);
    void setTxGain(float g);
    float gain() const { return m_gain; }

    // Read TX audio from shared memory (apps → radio).  macOS Native only;
    // other backends push TX through txAudioReady and return empty here.
    // Returns float32 stereo PCM, or empty if no data available.
    QByteArray readTxAudio(int maxFrames = 480);
    void setTxContext(const TxCoordinator::Context& context);

public slots:
    // Feed decoded DAX audio for a channel (1-8).
    // pcm format: native float32 stereo, 24 kHz.
    void feedDaxAudio(int channel, const QByteArray& pcm);

    // When transmitting, feed silence to all RX channels so apps don't starve.
    void setTransmitting(bool tx);
    void resetRxChannel(int channel);

    // DeviceMapped: re-read DaxRxDevice1..4 / DaxTxDevice and reopen the
    // devices that changed.  No-op for the Native backend.
    void reloadDeviceMapping();

signals:
    void txAudioReady(const QByteArray& pcm, const AetherSDR::TxCoordinator::Context& context);
    void daxRxLevel(int channel, float rms);
    void daxTxLevel(float rms);

private:
    bool openSharedMemory(int activeChannels, bool receiveOnly);   // macOS Native
    bool openDelegate(int activeChannels, bool receiveOnly);       // DeviceMapped, or Linux Native
    void closeSharedMemory();
    void setSharedMemoryTxContext(const TxCoordinator::Context& context);

    Backend m_backend{Backend::Native};
    QString m_lastError;
    // Delegates. Set before m_open goes true and cleared after it goes false,
    // so the feedDaxAudio fast path (which may run on PanadapterStream's
    // network thread) only dereferences them while the bridge is open.
    std::unique_ptr<DeviceMappedDax> m_mapped;
    // Linux Native delegate.  Declared unconditionally (Qt parent-owned raw
    // pointer) so the class layout never depends on HAVE_PIPEWIRE.
    PipeWireAudioBridge* m_pipewire{nullptr};

    struct RxTimingStats {
        QElapsedTimer windowElapsed;
        uint64_t writtenSamples{0};
        uint64_t trimmedSamples{0};
        uint32_t trimEvents{0};
        uint32_t overrunEvents{0};
        uint32_t peakBacklogSamples{0};
    };

    // m_open and m_channelGain are read on PanadapterStream's network thread
    // when feedDaxAudio runs via Qt::DirectConnection (the cross-platform DAX
    // RX fast path) and written from the GUI thread (open()/close(),
    // DaxApplet slider).  std::atomic gives the formal happens-before guarantee
    // that plain bool/float load/store would lack on weakly-ordered archs.
    std::atomic_bool m_open{false};
    // How many RX shm segments open() actually opened (bounded by maxSlices()).
    // Teardown loops still walk the full NUM_CHANNELS bound — closing an
    // unopened slot is a no-op. (#4854)
    int m_activeChannels{NUM_CHANNELS};
    bool m_receiveOnly{false};
    float m_gain{0.5f};  // -6 dB default — GUI-only
    std::atomic<float> m_channelGain[NUM_CHANNELS]{0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
    float m_txGain{0.5f};

    // RX channels (radio → apps)
    int  m_shmFds[NUM_CHANNELS]{-1, -1, -1, -1, -1, -1, -1, -1};
    DaxShmBlock* m_blocks[NUM_CHANNELS]{};

    // TX channel (apps → radio)
    int m_txShmFd{-1};
    DaxShmBlock* m_txBlock{nullptr};
    TxCoordinator::Context m_txContext;
    ::QTimer* m_txPollTimer{nullptr};

    void feedSilenceToAllChannels();
    static QString shmName(int channel);
    void logRxTimingSummary(int channel, DaxShmBlock* block, RxTimingStats& stats);

    std::atomic_bool m_transmitting{false};
    QTimer*  m_silenceTimer{nullptr};
    QElapsedTimer m_silenceElapsed;   // tracks wall-clock time for accurate silence fill
    qint64   m_silenceFramesWritten{0};  // stereo frames fed since m_silenceElapsed started

    // Wall-clock timestamp (ms) of the most recent real DAX RX packet on any
    // channel.  Written lock-free from the audio fast path (feedDaxAudio,
    // potentially on PanadapterStream's network thread); read by the
    // GUI-thread silence timer to decide when to self-stop.  Replaces the
    // old in-feedDaxAudio QTimer::stop() which was unsafe to call cross-thread.
    std::atomic<qint64> m_lastAudioMs{0};

    // Best-effort diagnostics — currently only touched by feedDaxAudio /
    // logRxTimingSummary on the same thread.  If a future GUI-thread
    // inspector reads these, expect torn 64-bit values; atomic-ify then.
    RxTimingStats m_rxTiming[NUM_CHANNELS];
};

} // namespace AetherSDR
