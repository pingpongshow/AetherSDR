#pragma once

#include "core/TxCoordinator.h"

#include <QByteArray>
#include <QObject>
#include <QPointer>
#include <QString>

namespace AetherSDR {

class AudioEngine;
class RadioModel;

// Keying + audio route for the fork's built-in soundcard-mode modulators
// (RTTY, PSK, SSTV, FT8/FT4/JT65/WSPR native TX, 2G ALE).
//
// In the fork these tools called RadioModel::setTransmit(true) and pushed
// their waveform into AudioEngine::feedDaxTxAudio(pcm). Upstream v26.12.1
// routes every transmission through TxCoordinator: TX audio must carry the
// Context of the admitted operation that keyed the radio, and the local MOX
// producer's operation does not admit another producer's media. This class is
// the same sequence upstream's own internal modems use
// (Ax25HfPacketDecodeDialog, RxPlaybackTransmitter):
//
//   key():   register producer → ensure dax_tx stream → AudioEngine DAX TX
//            mode (mic off the wire) → `transmit dax` hold → settle →
//            requestProducerPttOn(Dax) → captureDaxTxMedia
//   feedAudio(): AudioEngine::sendModemTxAudio(pcm, context)
//   unkey(): requestProducerPttOff(Dax) → release hold → restore DAX TX mode
//
// The owner keeps its existing "wait for RadioModel::radioTransmittingChanged
// (true) before producing audio" logic; nothing is sent to the radio until
// the PTT request has been admitted. One session per tool; sessions of
// different tools are independent producers and the coordinator arbitrates.
class ModemTxSession : public QObject {
    Q_OBJECT

public:
    ModemTxSession(RadioModel* radio, AudioEngine* audio, QObject* parent = nullptr);
    ~ModemTxSession() override;

    // True from key() until unkey()/failure, including the wait for the DAX TX
    // stream and the settle delay before PTT.
    bool keyed() const { return m_active; }
    // True once the PTT request was admitted (audio is accepted from here on).
    bool pttAdmitted() const { return m_pttAdmitted; }

public slots:
    // Start keying. Returns false (and emits failed()) when the request was
    // refused synchronously. Asynchronous refusals arrive through failed().
    bool key();
    // Release the transmitter. Safe to call when not keyed.
    void unkey();
    // 24 kHz stereo float32 interleaved. Dropped unless PTT was admitted.
    void feedAudio(const QByteArray& float32Stereo24k);

signals:
    void keyedChanged(bool keyed);
    // The session ended without the owner asking: refusal, timeout, or the
    // radio dropped TX (interlock, another client, operator MOX-off).
    void failed(const QString& reason);

private:
    bool bypassesDax() const;
    void beginWhenStreamReady();
    void requestPtt();
    void finish(bool aborted, const QString& failure);
    void notifyFailed(const QString& reason);

    QPointer<RadioModel>  m_radio;
    QPointer<AudioEngine> m_audio;
    TxCoordinator::Producer m_producer;
    TxCoordinator::Request  m_request;
    TxCoordinator::Context  m_context;
    quint64 m_generation{0};
    bool m_active{false};
    bool m_pendingStream{false};
    bool m_pttAdmitted{false};
    bool m_sawRadioTx{false};
    bool m_holdsTransmitDax{false};
    bool m_restoreAudioDaxMode{false};
    bool m_previousAudioDaxMode{false};
};

} // namespace AetherSDR
