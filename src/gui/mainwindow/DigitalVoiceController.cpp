#include "gui/mainwindow/DigitalVoiceController.h"

#include "gui/MainWindow.h"
#include "gui/DigitalVoiceDialog.h"
#include "gui/PanadapterApplet.h"
#include "gui/PanadapterStack.h"
#include "gui/SpectrumWidget.h"
#include "gui/VfoWidget.h"
#include "core/AppActivity.h"
#include "core/AppSettings.h"
#include "core/DaxTxPolicy.h"
#include "core/FreeDvEngine.h"
#include "core/LogManager.h"
#include "core/PcmFrame.h"
#include "core/TxCoordinator.h"
#include "core/backends/flex/PanadapterStream.h"
#include "models/SliceModel.h"
#include "models/TransmitModel.h"
#ifdef HAVE_RADE
#include "core/RADEEngine.h"
#endif

#include <QMessageBox>
#include <QSet>
#include <QStatusBar>
#include <QThread>
#include <QTimer>

#include <memory>

namespace AetherSDR {

DigitalVoiceController::DigitalVoiceController(MainWindow& mw)
    : QObject(&mw)
    , m_mw(mw)
{
}

DigitalVoiceController::~DigitalVoiceController() = default;

QString DigitalVoiceController::txCallsign() const
{
    // The dialog's "TX callsign" field (fork key). Empty → the station callsign.
    QString cs = AppSettings::instance().value("FreeDvTxCallsign", QString()).toString().trimmed();
    if (cs.isEmpty()) {
        cs = m_mw.m_radioModel.callsign().trimmed();
    }
    return cs.toUpper();
}

void DigitalVoiceController::handleSliceRemoved(int id)
{
    if (id == m_dvSliceId) {
        deactivateCodec2();
    }
}

void DigitalVoiceController::shutdownDigitalVoice()
{
    deactivateCodec2();
    if (m_dvDialog) {
        m_dvDialog->close();
    }
}

void DigitalVoiceController::activateDigitalVoice(int sliceId, DigitalVoiceMode mode)
{
    if (!availableDigitalVoiceModes().contains(mode)) {
        qCWarning(lcGui) << "Digital voice mode not available in this build:"
                         << digitalVoiceModeName(mode);
        return;
    }

    if (mode == DigitalVoiceMode::RadeV1) {
#ifdef HAVE_RADE
        // Upstream owns RADE (engine, EOO callsign, PTT hold, reporter).
        deactivateCodec2();
        m_mw.activateRADE(sliceId);
        // Fork behaviour kept: the dialog's TX callsign, when set, is what goes
        // into the RADE end-of-over frame (upstream otherwise uses the radio
        // callsign / FreeDvMyCallsign).
        const QString cs =
            AppSettings::instance().value("FreeDvTxCallsign", QString()).toString().trimmed().toUpper();
        if (!cs.isEmpty() && m_mw.m_radeEngine && m_mw.m_radeSliceId == sliceId) {
            RADEEngine* engine = m_mw.m_radeEngine;
            QMetaObject::invokeMethod(engine, [engine, cs] { engine->setTxCallsign(cs); },
                                      Qt::QueuedConnection);
        }
        refreshDialogState();
#endif
        return;
    }

    activateCodec2(sliceId, mode);
}

void DigitalVoiceController::deactivateDigitalVoice()
{
    if (codec2Active()) {
        deactivateCodec2();
    }
#ifdef HAVE_RADE
    else if (m_mw.m_radeSliceId >= 0) {
        m_mw.deactivateRADE();
    }
#endif
    refreshDialogState();
}

bool DigitalVoiceController::ensureDaxChannel(SliceModel* s)
{
    // The engine is fed from the slice's DAX RX channel. Fork behaviour kept:
    // a slice with no channel gets the first one no other slice uses, and the
    // previous assignment is restored on deactivation.
    int ch = s->daxChannel();
    if (ch < 1 || ch > 4) {
        QSet<int> used;
        for (SliceModel* other : m_mw.m_radioModel.slices()) {
            if (other != s) {
                used.insert(other->daxChannel());
            }
        }
        ch = 0;
        for (int c = 1; c <= 4; ++c) {
            if (!used.contains(c)) {
                ch = c;
                break;
            }
        }
        if (ch == 0) {
            m_mw.statusBar()->showMessage(
                QStringLiteral("Digital voice: no free DAX channel for this slice"), 5000);
            return false;
        }
        s->setDaxChannel(ch);
    }
    // Shares RADE's consumer id in the centralized DAX hold table (#3305):
    // RADE and codec2 are mutually exclusive, so the hold is never doubled.
    m_dvDaxChannel = ch;
    m_mw.m_radioModel.acquireDaxChannel(ch, PanadapterStream::DaxConsumer::Rade);
    return true;
}

void DigitalVoiceController::syncTransmitDax(bool dvOwnsTx)
{
    // Same rule as MainWindow::syncRadeTransmitDax(): on macOS / PipeWire the
    // slice-mode sync already drives `transmit dax` for a DIGU slice; elsewhere
    // hold the flag only while the DV slice is the TX slice, through
    // RadioModel's holder table so the operator's own setting comes back.
#if defined(Q_OS_MACOS) || defined(HAVE_PIPEWIRE)
    Q_UNUSED(dvOwnsTx);
#else
    constexpr auto kHolder = RadioModel::DaxTxFlagHolder::Rade;
    if (dvOwnsTx && m_mw.m_radioModel.hasCommandPlane()) {
        if (!m_mw.m_radioModel.transmitDaxHeldBy(kHolder)) {
            m_mw.m_radioModel.acquireTransmitDax(kHolder);
        }
        m_dvHoldsTransmitDax = true;
    } else if (m_dvHoldsTransmitDax) {
        m_mw.m_radioModel.releaseTransmitDax(kHolder);
        m_dvHoldsTransmitDax = false;
    }
#endif
}

void DigitalVoiceController::setVfoIndicator(int sliceId, bool active)
{
    // VfoWidget only has the digital-voice indicator when RADE or codec2 is
    // built in (VfoWidget.h). Builds with neither (the system-libs canary:
    // ENABLE_RADE=OFF, no libcodec2-dev) have nothing to update.
#if !defined(HAVE_RADE) && !defined(HAVE_DIGITAL_VOICE)
    Q_UNUSED(sliceId);
    Q_UNUSED(active);
#else
    if (!m_mw.m_panStack) {
        return;
    }
    for (PanadapterApplet* applet : m_mw.m_panStack->allApplets()) {
        SpectrumWidget* sw = applet ? applet->spectrumWidget() : nullptr;
        VfoWidget* vfo = sw ? sw->vfoWidget(sliceId) : nullptr;
        if (!vfo) {
            continue;
        }
        if (active) {
            vfo->setDigitalVoiceTag(digitalVoiceModeTag(m_dvMode));
            vfo->setRadeActive(true);
            vfo->setRadeSynced(false);
        } else {
            vfo->setRadeActive(false);
        }
    }
#endif
}

void DigitalVoiceController::activateCodec2(int sliceId, DigitalVoiceMode mode)
{
    if (m_dvSliceId == sliceId && m_dvMode == mode && codec2Active()) {
        return;
    }
    SliceModel* s = m_mw.m_radioModel.slice(sliceId);
    if (!s) {
        return;
    }
    if (!isCodec2Mode(mode) || !FreeDvEngine::isSupported()) {
        qCWarning(lcGui) << "Digital voice mode not available in this build:"
                         << digitalVoiceModeName(mode);
        return;
    }
    // Like RADE, the modem receives on a DAX channel; only a Flex has one.
    if (!m_mw.m_radioModel.panStream()) {
        QMessageBox::warning(&m_mw, QStringLiteral("FreeDV Unavailable"),
            QStringLiteral("FreeDV needs DAX audio, which this radio does not provide."));
        refreshDialogState();
        return;
    }

    // One engine at a time.
    deactivateCodec2();
#ifdef HAVE_RADE
    if (m_mw.m_radeSliceId >= 0) {
        m_mw.deactivateRADE();
    }
#endif

    auto* engine = new FreeDvEngine(mode);   // no parent — moved to worker thread
    {
        auto& as = AppSettings::instance();
        engine->setTxText(txCallsign());
        engine->setSquelch(as.value("FreeDvSquelchEnabled", "True").toString() == "True",
                           as.value("FreeDvSquelchSnrDb", "0.0").toString().toFloat());
    }

    // Save what activation changes so deactivation restores the slice exactly.
    m_dvPrevMode = s->mode();
    m_dvPrevFilterLo = s->filterLow();
    m_dvPrevFilterHi = s->filterHigh();
    m_dvPrevDaxChannel = s->daxChannel();
    m_dvPrevMute = s->audioMute();

    // Digital voice must be the TX slice to transmit modem audio.
    if (!s->isTxSlice()) {
        s->setTxSlice(true);
    }
    // codec2 FreeDV modes are USB on every band by FreeDV convention.
    s->setMode(QStringLiteral("DIGU"));
    s->setFilterWidth(0, 3500);

    m_dvSliceId = sliceId;
    m_dvMode = mode;
    if (!ensureDaxChannel(s)) {
        qCWarning(lcGui) << "Digital voice: slice" << sliceId
                         << "has no DAX channel — RX audio will not flow";
    }
    s->setAudioMute(true);

    m_dvEngine = engine;
    m_dvThread = new QThread(&m_mw);
    m_dvThread->setObjectName(QStringLiteral("FreeDvEngine"));
    m_dvEngine->moveToThread(m_dvThread);
    connect(m_dvThread, &QThread::finished, m_dvEngine, &QObject::deleteLater);
    AetherSDR::startStreamThread(m_dvThread);

    bool ok = false;
    QMetaObject::invokeMethod(m_dvEngine, [engine, &ok] { ok = engine->start(); },
                              Qt::BlockingQueuedConnection);
    if (!ok) {
        qCWarning(lcGui) << "Failed to start digital voice engine" << digitalVoiceModeName(mode);
        deactivateCodec2();
        return;
    }

    RadioModel& radio = m_mw.m_radioModel;
    AudioEngine* audio = m_mw.m_audio;
    radio.setDigitalVoiceTxSlice(sliceId);
    // Modem audio is sent as VITA-49 directly, exactly like RADE.
    radio.ensureDaxTxStream(DaxTxRequestReason::RadeModemTx);
    // Only route mic → engine while the DV slice IS the TX slice.
    audio->setRadeMode(s->isTxSlice());
    syncTransmitDax(s->isTxSlice());
    m_dvTxSliceConn = connect(s, &SliceModel::txSliceChanged, this, [this](bool tx) {
        if (!codec2Active()) {
            return;
        }
        m_mw.m_audio->setRadeMode(tx);
        syncTransmitDax(tx);
    });

    // ── TX path: mic → engine (worker) → sendModemTxAudio (audio thread) ──
    // Upstream stamps every raw-mic block with the TxCoordinator context of
    // the over that produced it; the engine carries it through to the modem
    // audio it yields, exactly like RADEEngine.
    connect(audio, &AudioEngine::txRawPcmReady, m_dvEngine,
            [engine](const QByteArray& pcm, const TxCoordinator::Context& context) {
        engine->feedTxAudio(pcm, context);
    }, Qt::QueuedConnection);
    QPointer<AudioEngine> audioPtr = audio;
    connect(m_dvEngine, &DigitalVoiceEngine::txModemReady, m_dvEngine,
            [audioPtr](const QByteArray& pcm, const TxCoordinator::Context& context) {
        if (!audioPtr) {
            return;
        }
        QMetaObject::invokeMethod(audioPtr.data(), [audioPtr, pcm, context] {
            if (audioPtr) {
                audioPtr->sendModemTxAudio(pcm, context);
            }
        }, Qt::QueuedConnection);
    }, Qt::DirectConnection);

    // New over: capture this producer's DAX TX media context and hand it to
    // the raw-mic tap (same as RADE's beginOver in activateRADE()).
    const TxCoordinator::Producer producer = radio.registerTxProducer(m_dvEngine);
    const auto beginOver = [this, producer, engine] {
        if (!codec2Active() || m_dvEngine != engine) {
            return;
        }
        const TxCoordinator::Context context = m_mw.m_radioModel.captureDaxTxMedia(producer);
        QMetaObject::invokeMethod(engine, [engine] { engine->resetTx(); }, Qt::QueuedConnection);
        AudioEngine* a = m_mw.m_audio;
        QMetaObject::invokeMethod(a, [a, context] { a->setRawMicrophoneContext(context); },
                                  Qt::QueuedConnection);
    };
    m_dvPttIntentConn = connect(&radio, &RadioModel::localTransmitEngaged, this, beginOver);
    m_dvMoxConn = connect(&radio.transmitModel(), &TransmitModel::moxChanged, this,
            [this, beginOver, engine](bool tx) {
        if (!codec2Active() || m_dvEngine != engine) {
            return;
        }
        if (tx) {
            beginOver();
        } else {
            // Flush encoder state so the next over starts clean.
            QMetaObject::invokeMethod(engine, [engine] { engine->resetTx(); }, Qt::QueuedConnection);
        }
    });

    // ── RX path: DAX RX → engine (worker) → decoded speech → speaker ──
    connect(radio.panStream(), &PanadapterStream::daxPcmReady, m_dvEngine,
            [this, engine, sliceId](int channel, const PcmFrame& frame) {
        // Runs on the engine thread; m_dvDaxChannel is an atomic mirror of the
        // DV slice's DAX channel so the worker never touches SliceModel.
        Q_UNUSED(sliceId);
        if (channel != m_dvDaxChannel.load()) {
            return;
        }
        const QByteArray pcm = frame.legacyStereo24();
        if (!pcm.isEmpty()) {
            engine->feedRxAudio(channel, pcm);
        }
    }, Qt::QueuedConnection);
    connect(m_dvEngine, &DigitalVoiceEngine::rxSpeechReady,
            audio, &AudioEngine::feedDecodedSpeech, Qt::QueuedConnection);

    // Follow a mid-session DAX channel edit on the DV slice.
    m_dvDaxConn = connect(s, &SliceModel::daxChannelChanged, this, [this](int newCh) {
        if (!codec2Active()) {
            return;
        }
        const int oldCh = m_dvDaxChannel.load();
        const int ch = (newCh >= 1 && newCh <= 8) ? newCh : 0;
        if (ch == oldCh) {
            return;
        }
        if (ch) {
            m_mw.m_radioModel.acquireDaxChannel(ch, PanadapterStream::DaxConsumer::Rade);
        }
        m_dvDaxChannel = ch;
        if (oldCh >= 1 && oldCh <= 8) {
            m_mw.m_radioModel.releaseDaxChannel(oldCh, PanadapterStream::DaxConsumer::Rade);
        }
    });

    // Leaving DIGU by any path (TCI, profile load, another client) ends DV so
    // audio_mute is never stranded — same rule as onRadeSliceModeChanged().
    m_dvModeConn = connect(s, &SliceModel::modeChanged, this, [this](const QString& m) {
        if (codec2Active() && m != QLatin1String("DIGU") && m != QLatin1String("DIGL")) {
            deactivateCodec2();
        }
    });

    if (!audio->isTxStreaming()) {
        m_mw.audioStartTx(radio.radioAddress(), 4991);
    }

    // Status fan-out (queued from the worker): VFO indicator + dialog.
    setVfoIndicator(sliceId, true);
    const auto vfoForDv = [this]() -> VfoWidget* {
        SliceModel* dvs = m_mw.m_radioModel.slice(m_dvSliceId);
        SpectrumWidget* sw = dvs ? m_mw.spectrumForSlice(dvs) : nullptr;
        return sw ? sw->vfoWidget(m_dvSliceId) : nullptr;
    };
    connect(m_dvEngine, &DigitalVoiceEngine::syncChanged, this, [this, vfoForDv](bool synced) {
#if defined(HAVE_RADE) || defined(HAVE_DIGITAL_VOICE)
        if (VfoWidget* vfo = vfoForDv()) {
            vfo->setRadeSynced(synced);
        }
#else
        Q_UNUSED(vfoForDv);
#endif
        if (m_dvDialog) {
            m_dvDialog->setSynced(synced);
        }
    });
    connect(m_dvEngine, &DigitalVoiceEngine::snrChanged, this, [this, vfoForDv](float snr) {
#if defined(HAVE_RADE) || defined(HAVE_DIGITAL_VOICE)
        if (VfoWidget* vfo = vfoForDv()) {
            vfo->setRadeSnr(snr);
        }
#else
        Q_UNUSED(vfoForDv);
#endif
        if (m_dvDialog) {
            m_dvDialog->setSnr(snr);
        }
    });
    connect(m_dvEngine, &DigitalVoiceEngine::freqOffsetChanged, this, [this, vfoForDv](float hz) {
#if defined(HAVE_RADE) || defined(HAVE_DIGITAL_VOICE)
        if (VfoWidget* vfo = vfoForDv()) {
            vfo->setRadeFreqOffset(hz);
        }
#else
        Q_UNUSED(vfoForDv);
#endif
        if (m_dvDialog) {
            m_dvDialog->setFreqOffset(hz);
        }
    });
    connect(m_dvEngine, &DigitalVoiceEngine::textReceived, this, [this, vfoForDv](const QString& text) {
#if defined(HAVE_RADE) || defined(HAVE_DIGITAL_VOICE)
        if (VfoWidget* vfo = vfoForDv()) {
            vfo->setRadeCallsign(text.trimmed().toUpper());
        }
#else
        Q_UNUSED(vfoForDv);
#endif
        if (m_dvDialog) {
            m_dvDialog->setReceivedText(text);
        }
    });

    refreshDialogState();
    qCInfo(lcGui) << "Digital voice" << digitalVoiceModeName(mode) << "activated on slice" << sliceId;
}

void DigitalVoiceController::deactivateCodec2()
{
    if (m_dvSliceId < 0 && !m_dvEngine) {
        return;
    }
    disconnect(m_dvModeConn);
    disconnect(m_dvDaxConn);
    disconnect(m_dvTxSliceConn);
    disconnect(m_dvMoxConn);
    disconnect(m_dvPttIntentConn);

    RadioModel& radio = m_mw.m_radioModel;
    AudioEngine* audio = m_mw.m_audio;
    const int sliceId = m_dvSliceId;
    const DigitalVoiceMode oldMode = m_dvMode;

    if (audio) {
        audio->setRadeMode(false);
        audio->clearTxAccumulators();   // flush stale modem data (self-marshals)
    }
    syncTransmitDax(false);
    radio.setDigitalVoiceTxSlice(-1);

    if (m_dvEngine) {
        DigitalVoiceEngine* engine = m_dvEngine;
        if (audio) {
            disconnect(audio, &AudioEngine::txRawPcmReady, engine, nullptr);
            disconnect(engine, nullptr, audio, nullptr);
        }
        if (PanadapterStream* ps = radio.panStream()) {
            disconnect(ps, &PanadapterStream::daxPcmReady, engine, nullptr);
        }
        disconnect(engine, nullptr, this, nullptr);
        if (m_dvThread && m_dvThread->isRunning()) {
            QMetaObject::invokeMethod(engine, [engine] { engine->stop(); },
                                      Qt::BlockingQueuedConnection);
        }
        if (m_dvThread) {
            m_dvThread->quit();
            m_dvThread->wait(2000);
            m_dvThread->deleteLater();
            m_dvThread = nullptr;
        }
        m_dvEngine = nullptr;   // deleteLater (thread finished) handles deletion
    }

    if (const int heldCh = m_dvDaxChannel.load(); heldCh >= 1 && heldCh <= 8) {
        radio.releaseDaxChannel(heldCh, PanadapterStream::DaxConsumer::Rade);
    }
    m_dvDaxChannel = 0;

    if (sliceId >= 0) {
        setVfoIndicator(sliceId, false);
        if (SliceModel* s = radio.slice(sliceId)) {
            s->setAudioMute(m_dvPrevMute);
            if (!m_dvPrevMode.isEmpty() && s->mode() != m_dvPrevMode) {
                s->setMode(m_dvPrevMode);
            }
            if (m_dvPrevFilterLo != 0 || m_dvPrevFilterHi != 0) {
                s->setFilterWidth(m_dvPrevFilterLo, m_dvPrevFilterHi);
            }
            if (m_dvPrevDaxChannel >= 0 && s->daxChannel() != m_dvPrevDaxChannel) {
                s->setDaxChannel(m_dvPrevDaxChannel);
            }
        }
    }
    m_dvPrevMode.clear();
    m_dvSliceId = -1;
    m_dvMode = DigitalVoiceMode::None;

    refreshDialogState();
    qCInfo(lcGui) << "Digital voice deactivated" << digitalVoiceModeName(oldMode);
}

void DigitalVoiceController::attachRadeToDialog()
{
#ifdef HAVE_RADE
    // Mirror upstream's RADE engine status into the dialog. The engine is
    // created inside activateRADE() and can also be started from the VFO /
    // RX applet toggles, so (re)attach whenever its identity changes.
    RADEEngine* engine = m_mw.m_radeEngine;
    if (!m_dvDialog || m_dialogRadeEngine == engine) {
        return;
    }
    m_dialogRadeEngine = engine;
    if (!engine) {
        return;
    }
    DigitalVoiceDialog* dlg = m_dvDialog;
    connect(engine, &RADEEngine::syncChanged, dlg, &DigitalVoiceDialog::setSynced);
    connect(engine, &RADEEngine::snrChanged, dlg, &DigitalVoiceDialog::setSnr);
    connect(engine, &RADEEngine::freqOffsetChanged, dlg, &DigitalVoiceDialog::setFreqOffset);
    connect(engine, &RADEEngine::eooCallsignReceived, dlg, &DigitalVoiceDialog::setReceivedText);
#endif
}

void DigitalVoiceController::refreshDialogState()
{
    if (!m_dvDialog) {
        return;
    }
    if (codec2Active()) {
        m_dvDialog->setActiveState(m_dvSliceId, m_dvMode, true);
        return;
    }
#ifdef HAVE_RADE
    if (m_mw.m_radeSliceId >= 0 && m_mw.m_radeEngine) {
        attachRadeToDialog();
        m_dvDialog->setActiveState(m_mw.m_radeSliceId, DigitalVoiceMode::RadeV1, true);
        return;
    }
    m_dialogRadeEngine = nullptr;
#endif
    m_dvDialog->setActiveState(-1, DigitalVoiceMode::None, false);
}

DigitalVoiceDialog* DigitalVoiceController::showDigitalVoiceDialog()
{
    if (!m_dvDialog) {
        m_dvDialog = new DigitalVoiceDialog(&m_mw.m_radioModel, &m_mw);
        m_dvDialog->setAttribute(Qt::WA_DeleteOnClose, false);
        // FreeDV Reporter publishing from this dialog is not ported: upstream's
        // reporter (Tools ▸ FreeDV Reporter…, FreeDvAutoReport) owns it for
        // RADE and FreeDvClient hard-codes the RADEV1 mode string.
        m_dvDialog->setReportingAvailable(false);
        connect(m_dvDialog, &DigitalVoiceDialog::activateRequested,
                this, &DigitalVoiceController::activateDigitalVoice);
        connect(m_dvDialog, &DigitalVoiceDialog::deactivateRequested,
                this, &DigitalVoiceController::deactivateDigitalVoice);
        connect(m_dvDialog, &DigitalVoiceDialog::txCallsignChanged, this, [this](const QString& cs) {
            if (DigitalVoiceEngine* engine = m_dvEngine) {
                QMetaObject::invokeMethod(engine, [engine, cs] { engine->setTxText(cs); },
                                          Qt::QueuedConnection);
            }
#ifdef HAVE_RADE
            const QString call = cs.trimmed().toUpper();
            if (RADEEngine* rade = m_mw.m_radeEngine; rade && !call.isEmpty()) {
                QMetaObject::invokeMethod(rade, [rade, call] { rade->setTxCallsign(call); },
                                          Qt::QueuedConnection);
            }
#endif
        });
        connect(m_dvDialog, &DigitalVoiceDialog::squelchChanged, this, [this](bool en, float thr) {
            if (DigitalVoiceEngine* engine = m_dvEngine) {
                QMetaObject::invokeMethod(engine, [engine, en, thr] { engine->setSquelch(en, thr); },
                                          Qt::QueuedConnection);
            }
        });
        // RADE can be started/stopped from the VFO and RX applet toggles
        // (upstream paths that do not know about this dialog): reconcile.
        m_dialogSyncTimer = new QTimer(m_dvDialog);
        m_dialogSyncTimer->setInterval(1000);
        connect(m_dialogSyncTimer, &QTimer::timeout, this, [this] {
            if (m_dvDialog && m_dvDialog->isVisible()) {
                refreshDialogState();
            }
        });
        m_dialogSyncTimer->start();
    }
    refreshDialogState();
    m_dvDialog->show();
    m_dvDialog->raise();
    m_dvDialog->activateWindow();
    return m_dvDialog;
}

} // namespace AetherSDR
