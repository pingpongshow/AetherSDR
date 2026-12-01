#pragma once

#include <QHash>
#include <QList>
#include <QMetaObject>
#include <QObject>
#include <QPointer>

class QTimer;

namespace AetherSDR {

class MainWindow;
class AudioRoutingDialog;

// Fork feature: per-slice RX audio routing (core/SliceAudioRouting.h,
// core/SliceAudioOutputs.h, gui/AudioRoutingDialog.h). A slice can be sent to
// an extra output device and/or an extra DAX bridge channel, and optionally
// removed from the main (mixed) output.
//
// The routed audio is the slice's own DAX RX channel, held through
// PanadapterStream's refcounted DAX channel table like every other in-process
// DAX consumer. With no SliceAudioRoute_* settings nothing is connected and
// no DAX channel is held.
//
// A QObject child of the window; a friend of MainWindow for m_radioModel,
// m_audio and m_daxBridge. Everything else about audio wiring (TX streams,
// RX taps, title-bar volume) is upstream's and lives in MainWindow.
class AudioRoutingController : public QObject {
public:
    explicit AudioRoutingController(MainWindow& mw);

    // Idempotent: call on start-up, when the dialog saves, and when slices /
    // DAX channels change.
    void applySliceAudioRouting();
    void showSliceAudioRoutingDialog();
    void restoreSliceRoutingMutes();   // on shutdown, while still connected

private:
    void wireSliceRoutingTriggers();
    void scheduleApply();
    void syncDaxChannelHolds(const QList<int>& wanted);

    MainWindow& m_mw;
    QTimer* m_applyTimer{nullptr};                 // Qt parent-owned
    QPointer<AudioRoutingDialog> m_sliceRoutingDialog;
    QHash<int, bool> m_routingMutedSlices;         // sliceId → mute before we muted it
    QList<int> m_heldDaxChannels;                  // DAX channels we hold for routing
    QMetaObject::Connection m_sliceDaxFeedConn;    // daxPcmReady → AudioEngine
    QMetaObject::Connection m_sliceBridgeConn;     // AudioEngine → DAX bridge
    QList<QMetaObject::Connection> m_sliceGainConns;
};

} // namespace AetherSDR
