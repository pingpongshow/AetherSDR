// ── Fork: G2 — external-control additions kept from the fork ──
// (was src/gui/mainwindow/ExternalControlsController.*; everything else in
// that controller was relocated April code that upstream's
// MainWindow_Controllers.cpp replaces.)
//
//  * Client-side paddle keyer for the modes the radio has no keyer for
//    (Ultimatic / Bug / Straight — core/CwKeyerLogic.h), selected with the
//    "Paddle keyer" combo in PhoneCwApplet (AppSettings "CwKeyerMode").
//  * Serial-port "CW Key" / "CW PTT" DTR/RTS outputs.

#include "MainWindow.h"

#include "AppletPanel.h"
#include "PhoneCwApplet.h"
#include "core/AppSettings.h"
#include "core/CwKeyerLogic.h"
#include "core/LogManager.h"
#include "models/RadioModel.h"
#include "models/SliceModel.h"
#include "models/TransmitModel.h"
#ifdef HAVE_SERIALPORT
#include "core/SerialPortController.h"
#endif

#include <QDateTime>
#include <QStatusBar>
#include <QTimer>

namespace AetherSDR {

// ── Client-side paddle keyer ────────────────────────────────────────────────

void MainWindow::applyForkCwKeyerMode(const QString& modeName)
{
    const CwKeyerMode mode = settingsDispatchMode(cwKeyerModeFromString(modeName));
    const bool clientSide = cwKeyerModeIsClientSide(mode);
    if (clientSide && !m_forkCwKeyerClientSide) {
        // Taking the paddles away from the radio / local iambic keyer:
        // release whatever they were holding.
        m_radioModel.sendCwPaddle(false, false, QStringLiteral("cw:client-keyer"));
    }
    m_forkCwKeyerClientSide = clientSide;
    if (m_forkCwPaddleKeyer) {
        m_forkCwPaddleKeyer->setMode(mode);   // aborts any element in progress (key-up)
    }
}

void MainWindow::ensureForkCwPaddleKeyer()
{
    if (m_forkCwPaddleKeyer) {
        return;
    }
    m_forkCwPaddleKeyer = new CwPaddleKeyer(this);
    // Keyer elements key the radio exactly like the local straight key:
    // same TX admission, sidetone and TUNE/ownership guards.
    connect(m_forkCwPaddleKeyer, &CwPaddleKeyer::keyChanged, this, [this](bool down) {
        setCwStraightKeyState(down, QStringLiteral("cw:client-keyer"));
    });
    auto& s = AppSettings::instance();
    applyForkCwKeyerMode(s.value("CwKeyerMode", "Radio").toString());
    m_forkCwPaddleKeyer->setWeight(s.value("CwKeyerWeight", "50").toInt());
    m_forkCwPaddleKeyer->setWpm(m_radioModel.transmitModel().cwSpeed());
    connect(&m_radioModel.transmitModel(), &TransmitModel::phoneStateChanged, this, [this] {
        m_forkCwPaddleKeyer->setWpm(m_radioModel.transmitModel().cwSpeed());
    });
    if (PhoneCwApplet* pc = m_appletPanel ? m_appletPanel->phoneCwApplet() : nullptr) {
        connect(pc, &PhoneCwApplet::cwKeyerModeChanged, this,
                [this](const QString& mode) { applyForkCwKeyerMode(mode); });
    }
    connect(&m_radioModel, &RadioModel::connectionStateChanged, this, [this](bool connected) {
        if (!connected) {
            m_forkCwPaddleKeyer->abort();
        }
    });
}

bool MainWindow::forkClientKeyerTakesPaddles(bool dit, bool dah)
{
    ensureForkCwPaddleKeyer();
    if (!m_forkCwKeyerClientSide) {
        return false;   // "Radio keyer": upstream's paddle path, untouched
    }
    m_forkCwPaddleKeyer->setPaddles(dit, dah);
    return true;
}

// ── Serial "CW Key" / "CW PTT" outputs ──────────────────────────────────────

#ifdef HAVE_SERIALPORT
// "CW PTT": asserted while the radio is transmitting on our behalf with the TX
// slice in CW/CWL (covers break-in, CWX and keyer-timed elements, which have
// no local key edge). Local straight-key activity is OR'd in inside
// SerialPortController::applyCwPtt() so the output leads the interlock.
void MainWindow::updateForkSerialCwPtt()
{
    if (!m_serialPort) {
        return;
    }
    bool cwMode = false;
    if (const SliceModel* ts = m_radioModel.txSlice()) {
        const QString mode = ts->mode();
        cwMode = (mode == QLatin1String("CW") || mode == QLatin1String("CWL"));
    }
    const bool tx = (m_forkSerialRadioTx && m_radioModel.txOwnedByUs())
        || m_radioModel.transmitModel().isTransmitting();
    const bool cwTx = cwMode && tx;
    QMetaObject::invokeMethod(m_serialPort, [this, cwTx] { m_serialPort->setCwTransmitting(cwTx); });
}

void MainWindow::wireForkSerialCwOutputs()
{
    // "CW Key" follows the local straight-key state from any key source
    // (serial input, MIDI, keyboard, TCI, client paddle keyer).
    connect(&m_radioModel, &RadioModel::cwKeyDownChanged, this, [this](bool down) {
        QMetaObject::invokeMethod(m_serialPort, [this, down] { m_serialPort->setCwKeyDown(down); });
    });
    // "CW PTT", local half: any accepted local key state (straight key or a
    // keyer element), so the output leads the interlock on key-down.
    connect(&m_radioModel, &RadioModel::localCwActivityChanged, this, [this](bool active) {
        QMetaObject::invokeMethod(m_serialPort, [this, active] { m_serialPort->setCwActivity(active); });
    });
    connect(&m_radioModel, &RadioModel::radioTransmittingChanged, this, [this](bool tx) {
        m_forkSerialRadioTx = tx;
        updateForkSerialCwPtt();
    });
    connect(&m_radioModel.transmitModel(), &TransmitModel::moxChanged, this,
            [this](bool) { updateForkSerialCwPtt(); });
}
#endif

// ── Auto-reconnect progress in the status bar ───────────────────────────────
// RadioModel retries in the background after an unexpected drop; show the
// attempt number and a live countdown so a retrying client can be told from a
// dead one. (Upstream's retry loop has no cap, so maxAttempts is 0 and
// reconnectAbandoned is never emitted.)
void MainWindow::wireForkReconnectProgress()
{
    auto attemptText = [](int attempt, int maxAttempts) {
        return maxAttempts > 0 ? QStringLiteral("attempt %1 of %2").arg(attempt).arg(maxAttempts)
                               : QStringLiteral("attempt %1").arg(attempt);
    };
    m_forkReconnectTicker = new QTimer(this);
    m_forkReconnectTicker->setInterval(250);
    connect(m_forkReconnectTicker, &QTimer::timeout, this, [this, attemptText] {
        const qint64 remainMs = m_forkReconnectDeadline - QDateTime::currentMSecsSinceEpoch();
        if (remainMs <= 0) {
            m_forkReconnectTicker->stop();
            return;
        }
        statusBar()->showMessage(QStringLiteral("Reconnecting to radio — %1 in %2s…")
                                     .arg(attemptText(m_forkReconnectAttempt, m_forkReconnectMax))
                                     .arg((remainMs + 999) / 1000));
    });
    connect(&m_radioModel, &RadioModel::reconnectScheduled, this,
            [this](int attempt, int maxAttempts, int delayMs) {
        m_forkReconnectDeadline = QDateTime::currentMSecsSinceEpoch() + delayMs;
        m_forkReconnectAttempt = attempt;
        m_forkReconnectMax = maxAttempts;
        m_forkReconnectTicker->start();
    });
    connect(&m_radioModel, &RadioModel::reconnectAttemptStarted, this,
            [this, attemptText](int attempt, int maxAttempts) {
        m_forkReconnectTicker->stop();
        m_forkReconnectShown = true;
        statusBar()->showMessage(QStringLiteral("Reconnecting to radio — %1…")
                                     .arg(attemptText(attempt, maxAttempts)));
    });
    connect(&m_radioModel, &RadioModel::connectionStateChanged, this, [this](bool connected) {
        if (!connected) {
            return;
        }
        // Clear a reconnect readout left over from the drop that led here.
        if (m_forkReconnectTicker->isActive() || m_forkReconnectShown) {
            m_forkReconnectTicker->stop();
            m_forkReconnectShown = false;
            statusBar()->clearMessage();
        }
    });
}

} // namespace AetherSDR
