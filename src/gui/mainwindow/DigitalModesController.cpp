#include "gui/mainwindow/DigitalModesController.h"

#include "gui/MainWindow.h"
#include "gui/mainwindow/DigitalVoiceController.h"
#include "gui/ModemTxSession.h"
#include "core/LogManager.h"
#include "core/PcmFrame.h"
#include "core/WeakSignalNativeDecoder.h"
#include "gui/HfFaxDialog.h"
#include "gui/RttyDialog.h"
#include "gui/PskDialog.h"
#include "gui/SstvDialog.h"
#include "gui/WeakSignalDialog.h"
#include "gui/WwvDialog.h"
#include "gui/Ale2gDialog.h"
#include "models/SliceModel.h"
#include <QMenu>
#include <QStatusBar>
#include <QDialog>
#include <QAction>
#include <QActionGroup>
#include <QPointer>
#include "core/AppSettings.h"

namespace AetherSDR {

DigitalModesController::DigitalModesController(MainWindow& mw)
    : QObject(&mw)
    , m_mw(mw)
{
    // One tap on upstream's normalized RX audio bus for all fork tool windows
    // (the fork tapped PanadapterStream::audioDataReady per dialog; that
    // signal is gone and the stream is rebuilt on a backend swap, while
    // RadioModel outlives it). Read-only fan-out: nothing here competes with
    // upstream's CW/RTTY DecoderAudioModel consumers or holds a DAX channel.
    connect(&m_mw.m_radioModel, &RadioModel::rxDemodAudioReady, this,
            [this](const PcmFrame& frame) {
        if (!anyAudioToolOpen()) {
            return;
        }
        // 24 kHz stereo float32; empty for a producer in any other format.
        const QByteArray pcm = frame.legacyStereo24();
        if (!pcm.isEmpty()) {
            feedRxAudio(pcm);
        }
    });
}

bool DigitalModesController::anyAudioToolOpen() const
{
    return m_hfFaxDialog || m_pskDialog || m_rttyDialog || m_sstvDialog
        || m_wwvDialog || m_ale2gDialog;
}

void DigitalModesController::feedRxAudio(const QByteArray& pcm)
{
    if (m_hfFaxDialog) {
        m_hfFaxDialog->feedAudio(pcm);
    }
    if (m_pskDialog) {
        m_pskDialog->feedAudio(pcm);
    }
    if (m_rttyDialog) {
        m_rttyDialog->feedAudio(pcm);
    }
    if (m_sstvDialog) {
        m_sstvDialog->feedAudio(pcm);
    }
    if (m_wwvDialog) {
        m_wwvDialog->feedAudio(pcm);
    }
    if (m_ale2gDialog) {
        m_ale2gDialog->feedAudio(pcm);
    }
}

void DigitalModesController::closeAllTools()
{
    // Close digital-mode tools first: they unkey any transmission they own
    // in their close handlers, which must run while RadioModel and the audio
    // engine still exist (ALE/PSK/RTTY/SSTV/FT8 could otherwise leave the
    // radio keyed or touch destroyed objects during shutdown).
    const QList<QPointer<QDialog>> digitalTools{
        m_ale2gDialog.data(), m_pskDialog.data(), m_rttyDialog.data(), m_sstvDialog.data(),
        m_weakSignalDialog.data(), m_hfFaxDialog.data(), m_wwvDialog.data()};
    for (const QPointer<QDialog>& tool : digitalTools) {
        if (tool) {
            tool->close();
        }
    }
}

HfFaxDialog* DigitalModesController::showHfFaxDialog()
{
    if (m_hfFaxDialog) {
        if (auto* slice = m_mw.activeSlice()) {
            m_hfFaxDialog->setActiveSlice(slice);
        }
        m_hfFaxDialog->raise();
        m_hfFaxDialog->activateWindow();
        return m_hfFaxDialog;
    }

    auto* dlg = new HfFaxDialog(&m_mw);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_hfFaxDialog = dlg;
    connect(dlg, &QDialog::finished, this, [this](int) {
        setExclusiveDigitalModeChecked(m_modeHfFaxAction, false);
    });

    if (auto* slice = m_mw.activeSlice()) {
        dlg->setActiveSlice(slice);
    }


    dlg->show();
    dlg->raise();
    dlg->activateWindow();
    return dlg;
}

PskDialog* DigitalModesController::showPskDialog()
{
    if (m_pskDialog) {
        if (auto* slice = m_mw.activeSlice()) {
            m_pskDialog->setActiveSlice(slice);
        }
        m_pskDialog->raise();
        m_pskDialog->activateWindow();
        return m_pskDialog;
    }

    auto* dlg = new PskDialog(&m_mw.m_radioModel, m_mw.m_audio, &m_mw);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_pskDialog = dlg;
    connect(dlg, &QDialog::finished, this, [this](int) {
        setExclusiveDigitalModeChecked(m_modePskAction, false);
    });

    if (auto* slice = m_mw.activeSlice()) {
        dlg->setActiveSlice(slice);
    }

    connect(dlg, &PskDialog::receptionReportReady,
            &m_mw, &MainWindow::submitDigitalReceptionReport);

    dlg->show();
    dlg->raise();
    dlg->activateWindow();
    return dlg;
}

RttyDialog* DigitalModesController::showRttyDialog()
{
    if (m_rttyDialog) {
        if (auto* slice = m_mw.activeSlice()) {
            m_rttyDialog->setActiveSlice(slice);
        }
        m_rttyDialog->raise();
        m_rttyDialog->activateWindow();
        return m_rttyDialog;
    }

    auto* dlg = new RttyDialog(&m_mw.m_radioModel, m_mw.m_audio, &m_mw);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_rttyDialog = dlg;
    connect(dlg, &QDialog::finished, this, [this](int) {
        setExclusiveDigitalModeChecked(m_modeRttyAction, false);
    });

    if (auto* slice = m_mw.activeSlice()) {
        dlg->setActiveSlice(slice);
    }

    connect(dlg, &RttyDialog::receptionReportReady,
            &m_mw, &MainWindow::submitDigitalReceptionReport);

    dlg->show();
    dlg->raise();
    dlg->activateWindow();
    return dlg;
}

SstvDialog* DigitalModesController::showSstvDialog()
{
    if (m_sstvDialog) {
        if (auto* slice = m_mw.activeSlice()) {
            m_sstvDialog->setActiveSlice(slice);
        }
        m_sstvDialog->raise();
        m_sstvDialog->activateWindow();
        return m_sstvDialog;
    }

    auto* dlg = new SstvDialog(&m_mw.m_radioModel, m_mw.m_audio, &m_mw);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_sstvDialog = dlg;
    connect(dlg, &QDialog::finished, this, [this](int) {
        setExclusiveDigitalModeChecked(m_modeSstvAction, false);
    });

    if (auto* slice = m_mw.activeSlice()) {
        dlg->setActiveSlice(slice);
    }


    dlg->show();
    dlg->raise();
    dlg->activateWindow();
    return dlg;
}

WeakSignalDialog* DigitalModesController::showWeakSignalDialog()
{
    if (m_weakSignalDialog) {
        if (auto* slice = m_mw.activeSlice()) {
            m_weakSignalDialog->setActiveSlice(slice);
        }
        m_weakSignalDialog->raise();
        m_weakSignalDialog->activateWindow();
        return m_weakSignalDialog;
    }

    WeakSignalNativeDecoder* decoder = m_mw.m_weakSignalDecoder;   // created in wireSpotSubsystem()
    if (!decoder) {
        qCWarning(lcGui) << "Weak-signal tool: native decoder not available";
        setExclusiveDigitalModeChecked(m_modeWeakSignalAction, false);
        return nullptr;
    }
    auto* dlg = new WeakSignalDialog(&m_mw.m_radioModel, decoder, m_mw.m_audio, &m_mw);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_weakSignalDialog = dlg;
    connect(dlg, &QDialog::finished, this, [this](int) {
        if (m_mw.m_weakSignalDecoder) {
            m_mw.m_weakSignalDecoder->stopListening();
        }
        setExclusiveDigitalModeChecked(m_modeWeakSignalAction, false);
    });

    if (auto* slice = m_mw.activeSlice()) {
        dlg->setActiveSlice(slice);
    }

    if (!decoder->isListening()) {
        decoder->startListening();
    }

    connect(dlg, &WeakSignalDialog::receptionReportReady,
            &m_mw, &MainWindow::submitDigitalReceptionReport);

    dlg->show();
    dlg->raise();
    dlg->activateWindow();
    return dlg;
}

WwvDialog* DigitalModesController::showWwvDialog()
{
    if (m_wwvDialog) {
        if (auto* slice = m_mw.activeSlice()) {
            m_wwvDialog->setActiveSlice(slice);
        }
        m_wwvDialog->raise();
        m_wwvDialog->activateWindow();
        return m_wwvDialog;
    }

    auto* dlg = new WwvDialog(&m_mw.m_radioModel, &m_mw);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_wwvDialog = dlg;
    connect(dlg, &QDialog::finished, this, [this](int) {
        setExclusiveDigitalModeChecked(m_modeWwvAction, false);
    });

    if (auto* slice = m_mw.activeSlice()) {
        dlg->setActiveSlice(slice);
    }


    dlg->show();
    dlg->raise();
    dlg->activateWindow();
    return dlg;
}

Ale2gDialog* DigitalModesController::showAle2gDialog()
{
    if (m_ale2gDialog) {
        if (auto* slice = m_mw.activeSlice()) {
            m_ale2gDialog->setActiveSlice(slice);
        }
        m_ale2gDialog->raise();
        m_ale2gDialog->activateWindow();
        return m_ale2gDialog;
    }

    auto* dlg = new Ale2gDialog(&m_mw.m_radioModel, &m_mw);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_ale2gDialog = dlg;
    connect(dlg, &QDialog::finished, this, [this](int) {
        setExclusiveDigitalModeChecked(m_modeAle2gAction, false);
    });

    if (auto* slice = m_mw.activeSlice()) {
        dlg->setActiveSlice(slice);
    }


    // 2G ALE transmit. The dialog only requests TX when its Transmit master
    // switch is on (default off, never persisted). Keying and modem audio go
    // through a ModemTxSession owned by the dialog: upstream's TxCoordinator
    // producer path (was RadioModel::setTransmit + AudioEngine::feedDaxTxAudio).
    auto* aleTx = new ModemTxSession(&m_mw.m_radioModel, m_mw.m_audio, dlg);
    connect(dlg, &Ale2gDialog::aleTransmitRequested, aleTx, [aleTx](bool on) {
        if (on) {
            aleTx->key();
        } else {
            aleTx->unkey();
        }
    });
    connect(dlg, &Ale2gDialog::aleTxAudioReady, aleTx, &ModemTxSession::feedAudio);
    connect(aleTx, &ModemTxSession::failed, dlg, [this](const QString& reason) {
        m_mw.statusBar()->showMessage(QStringLiteral("2G ALE TX ended: %1").arg(reason), 5000);
    });
    connect(&m_mw.m_radioModel, &RadioModel::radioTransmittingChanged,
            dlg, &Ale2gDialog::setRadioTransmitting);

    dlg->show();
    dlg->raise();
    dlg->activateWindow();
    return dlg;
}

void DigitalModesController::setExclusiveDigitalModeChecked(QAction* action, bool checked)
{
    if (!action) {
        return;
    }

    const QSignalBlocker blocker(action);
    action->setChecked(checked);
}

void DigitalModesController::closeExclusiveDigitalMode(QAction* action)
{
    if (!action) {
        return;
    }

    if (action == m_modeRttyAction) {
        if (m_rttyDialog && m_rttyDialog->isVisible()) {
            m_rttyDialog->close();
        }
        return;
    }

    if (action == m_modePskAction) {
        if (m_pskDialog && m_pskDialog->isVisible()) {
            m_pskDialog->close();
        }
        return;
    }

    if (action == m_modeHfFaxAction) {
        if (m_hfFaxDialog && m_hfFaxDialog->isVisible()) {
            m_hfFaxDialog->close();
        }
        return;
    }

    if (action == m_modeSstvAction) {
        if (m_sstvDialog && m_sstvDialog->isVisible()) {
            m_sstvDialog->close();
        }
        return;
    }

    if (action == m_modeWeakSignalAction) {
        if (m_weakSignalDialog && m_weakSignalDialog->isVisible()) {
            m_weakSignalDialog->close();
        }
        return;
    }

    if (action == m_modeWwvAction) {
        if (m_wwvDialog && m_wwvDialog->isVisible()) {
            m_wwvDialog->close();
        }
        return;
    }

    if (action == m_modeAle2gAction) {
        if (m_ale2gDialog && m_ale2gDialog->isVisible()) {
            m_ale2gDialog->close();
        }
    }
}

void DigitalModesController::closeExclusiveDigitalModesExcept(QAction* keepAction)
{
    QAction* actions[] = {
        m_modeRttyAction,
        m_modePskAction,
        m_modeHfFaxAction,
        m_modeSstvAction,
        m_modeWeakSignalAction,
        m_modeWwvAction,
        m_modeAle2gAction,
    };

    for (QAction* action : actions) {
        if (action && action != keepAction) {
            closeExclusiveDigitalMode(action);
        }
    }
}

void DigitalModesController::openExclusiveDigitalMode(QAction* action)
{
    if (!action) {
        return;
    }

    if (action == m_modeRttyAction) {
        showRttyDialog();
        return;
    }

    if (action == m_modePskAction) {
        showPskDialog();
        return;
    }

    if (action == m_modeHfFaxAction) {
        showHfFaxDialog();
        return;
    }

    if (action == m_modeSstvAction) {
        showSstvDialog();
        return;
    }

    if (action == m_modeWeakSignalAction) {
        showWeakSignalDialog();
        return;
    }

    if (action == m_modeWwvAction) {
        showWwvDialog();
        return;
    }

    if (action == m_modeAle2gAction) {
        showAle2gDialog();
    }
}

void DigitalModesController::buildModeMenu(QMenu* modeMenu)
{
    // Tool windows are mutually exclusive (ExclusiveOptional: at most one, and
    // un-checking closes it). Dropped from the fork's menu because upstream has
    // its own: the "CW" decode-panel toggle (upstream CW decoder UI), "FreeDV
    // Reporter" + "FreeDV Reporter spots" (Tools > FreeDV Reporter...), and the
    // data-modes help entry (Help > Configuring Data Modes...).
    m_exclusiveDigitalModeGroup = new QActionGroup(modeMenu);
    m_exclusiveDigitalModeGroup->setExclusionPolicy(QActionGroup::ExclusionPolicy::ExclusiveOptional);

    auto registerExclusiveDigitalModeAction = [this](QAction* action) {
        action->setCheckable(true);
        action->setMenuRole(QAction::NoRole);
        m_exclusiveDigitalModeGroup->addAction(action);
        connect(action, &QAction::toggled, this, [this, action](bool on) {
            if (on) {
                closeExclusiveDigitalModesExcept(action);
                openExclusiveDigitalMode(action);
            } else {
                closeExclusiveDigitalMode(action);
            }
        });
    };

    // Named so they cannot be mistaken for upstream's built-ins: the in-pan
    // RTTY decode panel and the on-radio AetherFT8 / AetherWSPR receivers.
    m_modeRttyAction = modeMenu->addAction("RTTY Terminal (TX/RX)");
    registerExclusiveDigitalModeAction(m_modeRttyAction);

    m_modePskAction = modeMenu->addAction("PSK Terminal (TX/RX)");
    registerExclusiveDigitalModeAction(m_modePskAction);

    m_modeHfFaxAction = modeMenu->addAction("HF-Fax / Weather Fax");
    registerExclusiveDigitalModeAction(m_modeHfFaxAction);

    m_modeSstvAction = modeMenu->addAction("SSTV");
    registerExclusiveDigitalModeAction(m_modeSstvAction);

    m_modeWeakSignalAction = modeMenu->addAction("FT8 / FT4 / JT65 / WSPR (client decoder)");
    registerExclusiveDigitalModeAction(m_modeWeakSignalAction);

    m_modeWwvAction = modeMenu->addAction("Time Stations");
    registerExclusiveDigitalModeAction(m_modeWwvAction);

    m_modeAle2gAction = modeMenu->addAction("2G ALE");
    registerExclusiveDigitalModeAction(m_modeAle2gAction);

    modeMenu->addSeparator();
    auto* freeDvDialogAct = modeMenu->addAction("FreeDV / Digital Voice...");
    freeDvDialogAct->setMenuRole(QAction::NoRole);
    connect(freeDvDialogAct, &QAction::triggered, this, [this] {
        if (m_mw.m_digitalVoiceCtl) {
            m_mw.m_digitalVoiceCtl->showDigitalVoiceDialog();
        }
    });
}

void DigitalModesController::setActiveSliceOnTools(SliceModel* s)
{
    if (m_hfFaxDialog) {
        m_hfFaxDialog->setActiveSlice(s);
    }
    if (m_pskDialog) {
        m_pskDialog->setActiveSlice(s);
    }
    if (m_rttyDialog) {
        m_rttyDialog->setActiveSlice(s);
    }
    if (m_sstvDialog) {
        m_sstvDialog->setActiveSlice(s);
    }
    if (m_weakSignalDialog) {
        m_weakSignalDialog->setActiveSlice(s);
    }
    if (m_wwvDialog) {
        m_wwvDialog->setActiveSlice(s);
    }
    if (m_ale2gDialog) {
        m_ale2gDialog->setActiveSlice(s);
    }
}

} // namespace AetherSDR
