#include "ModemTxSession.h"

#include "core/AudioEngine.h"
#include "core/DaxTxPolicy.h"
#include "core/LogManager.h"
#include "models/RadioModel.h"
#include "models/TransmitModel.h"

#include <QTimer>

namespace AetherSDR {

namespace {
// Same figures upstream's internal modems use (Ax25HfPacketDecodeDialog,
// RxPlaybackTransmitter): let `transmit dax=1` land before keying, and give a
// freshly requested dax_tx stream a bounded time to arrive.
constexpr int kDaxSettleMs = 150;
constexpr int kStreamWaitMs = 5000;
constexpr int kStreamPollMs = 50;
} // namespace

ModemTxSession::ModemTxSession(RadioModel* radio, AudioEngine* audio, QObject* parent)
    : QObject(parent)
    , m_radio(radio)
    , m_audio(audio)
{
    if (m_radio) {
        // The radio dropped TX without us asking (interlock, timeout, another
        // client, operator MOX-off): give back everything this session holds.
        connect(m_radio, &RadioModel::radioTransmittingChanged, this, [this](bool tx) {
            if (!m_active || !m_pttAdmitted) {
                return;
            }
            if (tx) {
                m_sawRadioTx = true;
            } else if (m_sawRadioTx) {
                finish(false, tr("the radio stopped transmitting"));
            }
        });
        connect(m_radio, &RadioModel::connectionStateChanged, this, [this](bool connected) {
            if (!connected && m_active) {
                finish(true, tr("the radio disconnected"));
            }
        });
    }
}

ModemTxSession::~ModemTxSession()
{
    if (m_active) {
        finish(true, QString());
    }
    m_producer.invalidate();
}

bool ModemTxSession::bypassesDax() const
{
    if (!m_radio) {
        return false;
    }
    // HL2 host-modulates and seam backends (Icom) take TX audio over the seam:
    // neither has a dax_tx stream to wait for (see Ax25HfPacketDecodeDialog).
    const RadioCapabilities caps = m_radio->backendCapabilities();
    return caps.hostModulates || caps.takesTxAudioOverSeam;
}

bool ModemTxSession::key()
{
    if (m_active) {
        return true;
    }
    QString why;
    if (!m_radio || !m_audio) {
        why = tr("the radio or audio engine is gone");
    } else if (!m_radio->isConnected()) {
        why = tr("no radio is connected");
    } else if (!m_radio->backendCapabilities().canTransmit) {
        why = tr("this radio cannot transmit");
    }
    if (why.isEmpty()) {
        if (!m_producer.valid()) {
            m_producer = m_radio->registerTxProducer(this);
        }
        m_request = m_producer.request();
        if (!m_request.valid()) {
            why = tr("the transmit request is not valid");
        }
    }
    if (!why.isEmpty()) {
        qCWarning(lcAudio).noquote() << "ModemTxSession: key refused:" << why;
        notifyFailed(why);
        return false;
    }

    ++m_generation;
    m_active = true;
    m_pttAdmitted = false;
    m_sawRadioTx = false;
    m_context = {};
    emit keyedChanged(true);

    const bool bypass = bypassesDax();
    if (!bypass) {
        m_radio->noteDaxTxInput(m_request);
    }
    if (!bypass && m_audio->txStreamId() == 0) {
        m_pendingStream = true;
        // Internal modem waveform sent as VITA-49 directly, like AetherModem:
        // no OS DAX device is claimed, so the same policy reason applies.
        if (!m_radio->ensureDaxTxStream(DaxTxRequestReason::AetherModemAx25Tx)) {
            finish(true, tr("DAX TX stream policy rejected stream creation"));
            return false;
        }
        const quint64 gen = m_generation;
        auto* poll = new QTimer(this);
        poll->setInterval(kStreamPollMs);
        connect(poll, &QTimer::timeout, this, [this, poll, gen] {
            if (!m_active || gen != m_generation || !m_pendingStream) {
                poll->stop();
                poll->deleteLater();
                return;
            }
            if (m_audio && m_audio->txStreamId() != 0) {
                poll->stop();
                poll->deleteLater();
                beginWhenStreamReady();
            }
        });
        poll->start();
        QTimer::singleShot(kStreamWaitMs, this, [this, gen] {
            if (m_active && m_pendingStream && gen == m_generation) {
                finish(true, tr("DAX TX stream did not arrive within %1 ms").arg(kStreamWaitMs));
            }
        });
        return true;
    }

    beginWhenStreamReady();
    return m_active;
}

void ModemTxSession::beginWhenStreamReady()
{
    if (!m_active) {
        return;
    }
    if (!m_radio || !m_audio) {
        finish(true, tr("the radio or audio engine disappeared before TX"));
        return;
    }
    m_pendingStream = false;

    // Local DAX TX mode keeps the microphone off the wire while the modem
    // modulates; `transmit dax` tells a FLEX to take its modulator input from
    // the dax_tx stream. Both are handed back in finish(): the previous
    // AudioEngine mode is restored and RadioModel's holder table returns the
    // operator's own `transmit dax` setting (external DAX modem users, #2315).
    m_previousAudioDaxMode = m_audio->isDaxTxMode();
    m_restoreAudioDaxMode = true;
    m_audio->setDaxTxMode(true);
    if (!bypassesDax()) {
        // TODO(fork): shares AetherModem's holder bit; a dedicated
        // RadioModel::DaxTxFlagHolder value would be cleaner (models package).
        m_radio->acquireTransmitDax(RadioModel::DaxTxFlagHolder::Ax25);
        m_holdsTransmitDax = true;
    }

    const quint64 gen = m_generation;
    QTimer::singleShot(kDaxSettleMs, this, [this, gen] {
        if (m_active && gen == m_generation) {
            requestPtt();
        }
    });
}

void ModemTxSession::requestPtt()
{
    if (!m_radio) {
        finish(true, tr("the radio model disappeared before PTT"));
        return;
    }
    if (!m_request.valid()) {
        finish(true, tr("the transmit request is no longer valid"));
        return;
    }
    if (!m_radio->requestProducerPttOn(m_request, TransmitModel::PttSource::Dax)) {
        finish(true, tr("PTT request was refused"));
        return;
    }
    m_context = m_radio->captureDaxTxMedia(m_request);
    m_pttAdmitted = true;
    if (m_radio->isRadioTransmitting()) {
        m_sawRadioTx = true;
    }
}

void ModemTxSession::feedAudio(const QByteArray& float32Stereo24k)
{
    if (!m_active || !m_pttAdmitted || !m_audio || float32Stereo24k.isEmpty()) {
        return;
    }
    QPointer<AudioEngine> audio = m_audio;
    QMetaObject::invokeMethod(m_audio, [audio, pcm = float32Stereo24k, context = m_context] {
        if (audio) {
            audio->sendModemTxAudio(pcm, context);
        }
    }, Qt::QueuedConnection);
}

void ModemTxSession::notifyFailed(const QString& reason)
{
    // Always queued: a refusal can happen inside key(), in the middle of the
    // owner's own "start transmission" bookkeeping.
    QMetaObject::invokeMethod(this, [this, reason] { emit failed(reason); },
                              Qt::QueuedConnection);
}

void ModemTxSession::unkey()
{
    if (m_active) {
        finish(false, QString());
    }
}

void ModemTxSession::finish(bool aborted, const QString& failure)
{
    if (!m_active) {
        return;
    }
    m_active = false;
    m_pendingStream = false;
    ++m_generation;

    if (m_radio) {
        if (m_pttAdmitted) {
            if (aborted) {
                m_radio->abortProducerPtt(m_request, TransmitModel::PttSource::Dax);
            } else {
                m_radio->requestProducerPttOff(m_request, TransmitModel::PttSource::Dax);
            }
        }
        if (m_holdsTransmitDax) {
            m_radio->releaseTransmitDax(RadioModel::DaxTxFlagHolder::Ax25);
        }
    }
    m_holdsTransmitDax = false;
    m_pttAdmitted = false;
    m_sawRadioTx = false;
    m_request = {};
    if (m_audio) {
        if (m_restoreAudioDaxMode) {
            m_audio->setDaxTxMode(m_previousAudioDaxMode);
        }
        m_audio->discardTxMedia(m_context);   // self-marshals
    }
    m_restoreAudioDaxMode = false;
    m_context = {};

    emit keyedChanged(false);
    if (!failure.isEmpty()) {
        qCInfo(lcAudio).noquote() << "ModemTxSession: ended:" << failure;
        notifyFailed(failure);
    }
}

} // namespace AetherSDR
