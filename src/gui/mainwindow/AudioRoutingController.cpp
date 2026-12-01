#include "gui/mainwindow/AudioRoutingController.h"

#include "gui/MainWindow.h"
#include "gui/AudioRoutingDialog.h"
#include "core/AppSettings.h"
#include "core/AudioEngine.h"
#include "core/LogManager.h"
#include "core/PcmFrame.h"
#include "core/SliceAudioOutputs.h"
#include "core/SliceAudioRouting.h"
#include "core/backends/flex/PanadapterStream.h"
#include "models/RadioModel.h"
#include "models/SliceModel.h"
#if defined(Q_OS_MACOS)
#include "core/VirtualAudioBridge.h"
#elif defined(HAVE_PIPEWIRE)
#include "core/PipeWireAudioBridge.h"
#endif

#include <QSet>
#include <utility>
#include <QTimer>

namespace AetherSDR {

namespace {
// Per-slice routing's own holder bit in PanadapterStream's DAX channel table.
// PanadapterStream::DaxConsumer names values 0-6; the holder mask is a quint8,
// so bit 7 is free. Integrator: add `SliceRouting = 7` (+ daxConsumerName) to
// the enum in core/backends/flex/PanadapterStream.h and use it here.
constexpr PanadapterStream::DaxConsumer kSliceRoutingDaxConsumer =
    static_cast<PanadapterStream::DaxConsumer>(7);

// core/SliceAudioOutputs routes radio DAX channels 1-4.
constexpr int kMaxRoutedDaxChannel = 4;
} // namespace

AudioRoutingController::AudioRoutingController(MainWindow& mw)
    : QObject(&mw)
    , m_mw(mw)
{
    wireSliceRoutingTriggers();
}

// Default (no SliceAudioRoute_* keys): nothing is connected and AudioEngine
// has no extra sinks — identical to the behaviour without this feature.

void AudioRoutingController::showSliceAudioRoutingDialog()
{
    if (!m_sliceRoutingDialog) {
        m_sliceRoutingDialog = new AudioRoutingDialog(&m_mw.m_radioModel, &m_mw);
        connect(m_sliceRoutingDialog, &AudioRoutingDialog::routesChanged,
                this, &AudioRoutingController::applySliceAudioRouting);
    }
    applySliceAudioRouting();   // refresh warnings
    m_sliceRoutingDialog->show();
    m_sliceRoutingDialog->raise();
}

void AudioRoutingController::applySliceAudioRouting()
{
    PanadapterStream* panStream = m_mw.m_radioModel.panStream();
    const QMap<QChar, SliceAudioRoute> routes = AudioRoutingDialog::loadRoutes();
    QVector<SliceAudioInfo> infos;
    // Per-slice audio comes from DAX RX, which only a Flex backend provides
    // (panStream() is null elsewhere): plan nothing there.
    if (panStream) {
        for (SliceModel* s : m_mw.m_radioModel.slices()) {
            if (!s) {
                continue;
            }
            infos.append({s->sliceId(),
                          QChar(QLatin1Char(static_cast<char>('A' + s->sliceId() % 26))),
                          s->daxChannel()});
        }
    }
#if defined(Q_OS_MACOS) || defined(HAVE_PIPEWIRE)
    const bool bridgeRunning = m_mw.m_daxBridge != nullptr;
#else
    const bool bridgeRunning = false;
#endif
    const SliceAudioPlan plan = planSliceAudioRouting(routes, infos, bridgeRunning);

    // Radio-side mute for "not on main output" (the mixed stream cannot be
    // un-mixed).  Remember the user's mute so it can be restored; never
    // persisted (audio_mute is radio-authoritative).
    QSet<int> wantMuted;
    for (const SliceAudioPlanEntry& e : plan.entries) {
        if (e.removeFromMain) {
            wantMuted.insert(e.sliceId);
        }
    }
    for (auto it = m_routingMutedSlices.begin(); it != m_routingMutedSlices.end();) {
        if (!wantMuted.contains(it.key())) {
            if (SliceModel* s = m_mw.m_radioModel.slice(it.key())) {
                s->setAudioMute(it.value());
            }
            it = m_routingMutedSlices.erase(it);
        } else {
            ++it;
        }
    }
    for (int id : wantMuted) {
        SliceModel* s = m_mw.m_radioModel.slice(id);
        if (s && !m_routingMutedSlices.contains(id)) {
            m_routingMutedSlices.insert(id, s->audioMute());
            s->setAudioMute(true);
        }
    }

    // Runtime table + client-side mirror of audio_level / audio_pan.
    QVector<SliceRouteRuntime> runtime;
    QList<int> wantedChannels;
    for (QMetaObject::Connection& c : m_sliceGainConns) {
        disconnect(c);
    }
    m_sliceGainConns.clear();
    for (const SliceAudioPlanEntry& e : plan.entries) {
        SliceModel* s = m_mw.m_radioModel.slice(e.sliceId);
        if (!s) {
            continue;
        }
        auto gainFor = [this, id = e.sliceId](SliceModel* sl) {
            const bool userMute = m_routingMutedSlices.contains(id)
                                      ? m_routingMutedSlices.value(id) : sl->audioMute();
            return sliceOutputGains(sl->audioGain(), sl->audioPan(), userMute);
        };
        runtime.append({e.sliceId, e.sourceDaxChannel, e.outputDevice, e.bridgeChannel, gainFor(s)});
        auto push = [this, s, gainFor, id = e.sliceId] {
            const StereoGain g = gainFor(s);
            QMetaObject::invokeMethod(m_mw.m_audio, [audio = m_mw.m_audio, id, g] {
                audio->setSliceRouteGain(id, g);
            });
        };
        m_sliceGainConns << connect(s, &SliceModel::audioGainChanged, this, push)
                         << connect(s, &SliceModel::audioPanChanged, this, push)
                         << connect(s, &SliceModel::audioMuteChanged, this, push);
        if (e.sourceDaxChannel >= 1 && e.sourceDaxChannel <= kMaxRoutedDaxChannel
            && !wantedChannels.contains(e.sourceDaxChannel)) {
            wantedChannels.append(e.sourceDaxChannel);
        }
    }
    QMetaObject::invokeMethod(m_mw.m_audio, [audio = m_mw.m_audio, runtime] {
        audio->setSliceAudioRoutes(runtime);
    });

    // Hold the routed slices' DAX RX channels (refcounted with the DAX bridge,
    // TCI, RADE … — the radio stream exists while anyone holds the channel).
    syncDaxChannelHolds(wantedChannels);

    // Only connect the DAX tap when something is routed.
    disconnect(m_sliceDaxFeedConn);
    disconnect(m_sliceBridgeConn);
    if (!runtime.isEmpty() && panStream) {
        m_sliceDaxFeedConn = connect(panStream, &PanadapterStream::daxPcmReady, this,
                                     [audio = m_mw.m_audio](int channel, const PcmFrame& frame) {
            const QByteArray pcm = frame.legacyStereo24();   // float32 stereo, 24 kHz
            if (pcm.isEmpty()) {
                return;
            }
            QMetaObject::invokeMethod(audio, [audio, channel, pcm] {
                audio->feedSliceDaxAudio(channel, pcm);
            }, Qt::QueuedConnection);
        });
#if defined(Q_OS_MACOS) || defined(HAVE_PIPEWIRE)
        m_sliceBridgeConn = connect(m_mw.m_audio, &AudioEngine::sliceDaxFeedReady, this,
                                    [this](int ch, const QByteArray& pcm) {
            if (m_mw.m_daxBridge) {
                m_mw.m_daxBridge->feedDaxAudio(ch, pcm);
            }
        }, Qt::QueuedConnection);
#endif
    }
    if (!plan.warnings.isEmpty()) {
        qCInfo(lcAudio) << "Slice audio routing:" << plan.warnings;
    }
    if (m_sliceRoutingDialog) {
        m_sliceRoutingDialog->setPlanWarnings(plan.warnings);
    }
}

void AudioRoutingController::syncDaxChannelHolds(const QList<int>& wanted)
{
    for (int ch : std::as_const(m_heldDaxChannels)) {
        if (!wanted.contains(ch)) {
            m_mw.m_radioModel.releaseDaxChannel(ch, kSliceRoutingDaxConsumer);
        }
    }
    for (int ch : wanted) {
        // Idempotent per holder; re-asserted on every apply so a hold dropped
        // by a reconnect (the table is reset on disconnect) comes back.
        m_mw.m_radioModel.acquireDaxChannel(ch, kSliceRoutingDaxConsumer);
    }
    m_heldDaxChannels = wanted;
}

void AudioRoutingController::restoreSliceRoutingMutes()
{
    for (auto it = m_routingMutedSlices.cbegin(); it != m_routingMutedSlices.cend(); ++it) {
        if (SliceModel* s = m_mw.m_radioModel.slice(it.key())) {
            s->setAudioMute(it.value());
        }
    }
    m_routingMutedSlices.clear();
}

void AudioRoutingController::scheduleApply()
{
    m_applyTimer->start();
}

void AudioRoutingController::wireSliceRoutingTriggers()
{
    // Coalesce bursts (slice list on connect) into one apply.
    m_applyTimer = new QTimer(this);
    m_applyTimer->setSingleShot(true);
    m_applyTimer->setInterval(250);
    connect(m_applyTimer, &QTimer::timeout, this, [this] {
        if (m_mw.m_radioModel.isConnected()) {
            applySliceAudioRouting();
        }
    });
    auto watchSlice = [this](SliceModel* s) {
        if (s) {
            connect(s, &SliceModel::daxChannelChanged, this, [this](int) { scheduleApply(); });
        }
    };
    for (SliceModel* s : m_mw.m_radioModel.slices()) {
        watchSlice(s);
    }
    connect(&m_mw.m_radioModel, &RadioModel::sliceAdded, this, [this, watchSlice](SliceModel* s) {
        watchSlice(s);
        scheduleApply();
    });
    connect(&m_mw.m_radioModel, &RadioModel::sliceRemoved, this, [this](int) { scheduleApply(); });
    connect(&m_mw.m_radioModel, &RadioModel::connectionStateChanged, this,
            [this](bool connected) {
        if (connected) {
            scheduleApply();
        } else {
            // The radio keeps any routing mute after an unexpected disconnect;
            // forget our bookkeeping so a reconnect re-evaluates from scratch.
            // PanadapterStream drops its DAX channel table on disconnect too.
            m_routingMutedSlices.clear();
            m_heldDaxChannels.clear();
        }
    });
    if (m_mw.m_radioModel.isConnected()) {
        scheduleApply();
    }
}

} // namespace AetherSDR
