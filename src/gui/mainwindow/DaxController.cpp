#include "gui/mainwindow/DaxController.h"

#include "gui/MainWindow.h"
#include "gui/AppletPanel.h"
#include "gui/DaxApplet.h"
#include "core/LogManager.h"
#include "models/RadioModel.h"
#include "models/SliceModel.h"

#ifdef Q_OS_MACOS
#include "core/DeviceMappedDax.h"
#include "core/MacDaxDriver.h"
#include "core/VirtualAudioBridge.h"
#include "gui/DaxDeviceMappingDialog.h"

#include <QMessageBox>
#include <QPushButton>
#include <QStatusBar>
#include <QTimer>
#endif

namespace AetherSDR {

DaxController::DaxController(MainWindow& mw)
    : QObject(&mw)
    , m_mw(mw)
{
}

bool DaxController::txSliceUsesDax() const
{
    if (!m_mw.m_radioModel.backendCapabilities().canTransmit) {
        return false;
    }
    for (SliceModel* sl : m_mw.m_radioModel.slices()) {
        if (sl && sl->isTxSlice()) {
            // Keep in step with updateDaxTxMode() in MainWindow_Wiring.cpp.
            const QString m = sl->mode();
            return m == "DIGU" || m == "DIGL" || m == "RTTY"
                || m == "DFM"  || m == "NFM"  || m == "NT";
        }
    }
    return false;
}

#ifdef Q_OS_MACOS
bool DaxController::prepareStart()
{
    VirtualAudioBridge::Backend backend = VirtualAudioBridge::configuredBackend();
    if (backend == VirtualAudioBridge::Backend::DeviceMapped && !DeviceMappedDax::hasAnyMapping()) {
        // Device-mapped DAX (virtual cables) needs at least one mapping first.
        DaxDeviceMappingDialog dlg(&m_mw);
        if (dlg.exec() != QDialog::Accepted) {
            return false;
        }
        backend = VirtualAudioBridge::configuredBackend();
        if (backend == VirtualAudioBridge::Backend::DeviceMapped
            && !DeviceMappedDax::hasAnyMapping()) {
            return false;
        }
    }

    // The virtual audio driver ships inside the app bundle (like SmartSDR's
    // DAX) and is installed/updated here on first use. Not needed for the
    // device-mapped backend.
    if (backend == VirtualAudioBridge::Backend::Native && !ensureMacDaxDriver()) {
        return false;
    }
    return true;
}

QString DaxController::openFailureText() const
{
    const DaxBridge* bridge = m_mw.m_daxBridge;
    if (bridge && bridge->backend() == VirtualAudioBridge::Backend::DeviceMapped) {
        return QStringLiteral("AetherSDR could not open the DAX audio devices.\n\n%1\n\n"
                              "Check Settings → DAX Audio Devices…").arg(bridge->lastError());
    }
    return QStringLiteral("AetherSDR could not open the DAX audio bridge.\n\n"
                          "If the DAX driver was just installed, quit and relaunch "
                          "AetherSDR and try again.");
}

// Returns true when the installed driver can be used right now. Otherwise it
// offers to install (or update) the bundled driver; after a successful
// install DAX is started automatically, so callers just return false.
bool DaxController::ensureMacDaxDriver()
{
    using State = MacDaxDriver::State;
    const State st = MacDaxDriver::state();
    if (st == State::Current || st == State::InstalledOnly) {
        return true;
    }
    if (st == State::NotBundled) {
        qCWarning(lcDax) << "MainWindow: DAX HAL plugin not installed and not bundled";
        QMessageBox::warning(&m_mw, "DAX Audio Driver Missing",
            "The AetherSDR DAX audio driver is not installed on this Mac, and this "
            "build does not include it.\n\nInstall the DAX Virtual Audio Driver from the "
            "AetherSDR DMG package, then enable DAX again.");
        return false;
    }
    if (m_macDaxDriver && m_macDaxDriver->isBusy()) {
        return false;
    }

    const bool outdated = (st == State::Outdated);
    if (outdated && m_daxDriverUpdateDeclined) {
        return true;  // keep using the installed driver this session
    }
    QMessageBox box(QMessageBox::Question,
                    outdated ? "Update DAX Audio Driver" : "Install DAX Audio Driver",
                    outdated
                        ? "A newer AetherSDR DAX audio driver is included with this version."
                        : "DAX needs the AetherSDR virtual audio driver.",
                    QMessageBox::NoButton, &m_mw);
    box.setInformativeText(
        "It adds \"AetherSDR DAX\" audio devices for WSJT-X, fldigi, VARA and other "
        "digital-mode apps.\n\nmacOS will ask for an administrator password. System audio "
        "restarts for a moment while the driver loads.");
    QPushButton* installBtn = box.addButton(outdated ? "Update Driver" : "Install Driver",
                                            QMessageBox::AcceptRole);
    box.addButton(outdated ? "Not Now" : QStringLiteral("Cancel"), QMessageBox::RejectRole);
    box.setDefaultButton(installBtn);
    box.exec();
    if (box.clickedButton() != installBtn) {
        if (outdated) {
            m_daxDriverUpdateDeclined = true;
            return true;
        }
        return false;
    }

    if (!m_macDaxDriver) {
        m_macDaxDriver = new MacDaxDriver(this);
        connect(m_macDaxDriver, &MacDaxDriver::installFinished,
                this, [this](bool ok, const QString& message) {
            m_mw.statusBar()->showMessage(message, 6000);
            if (!ok) {
                if (!message.contains("cancelled")) {
                    QMessageBox::warning(&m_mw, "DAX Audio Driver", message);
                }
                return;
            }
            // coreaudiod needs a moment to reload HAL plug-ins.
            QTimer::singleShot(2500, this, [this]() { restartDax(); });
        });
    }
    m_mw.statusBar()->showMessage("Installing DAX audio driver…");
    m_macDaxDriver->install();
    return false;
}

void DaxController::restartDax()
{
    const bool started = m_mw.m_radioModel.isConnected() && m_mw.startDax();
    if (m_mw.m_appletPanel && m_mw.m_appletPanel->daxApplet()) {
        m_mw.m_appletPanel->daxApplet()->setDaxEnabled(started);
    }
}

void DaxController::applyDaxDeviceSettings(bool backendChanged)
{
    if (!m_mw.m_daxBridge) {
        return;   // applies on next DAX start
    }
    if (backendChanged) {
        // startDax() re-derives the DAX TX mode from the TX slice, so a
        // restart here does not leave a digital-mode TX slice unmodulated.
        m_mw.stopDax();
        restartDax();
    } else {
        m_mw.m_daxBridge->reloadDeviceMapping();
    }
}

void DaxController::showDaxDeviceMappingDialog()
{
    DaxDeviceMappingDialog dlg(&m_mw);
    if (dlg.exec() == QDialog::Accepted) {
        applyDaxDeviceSettings(dlg.backendChanged());
    }
}
#endif // Q_OS_MACOS

} // namespace AetherSDR
