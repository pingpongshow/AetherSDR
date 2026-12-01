// ── Fork: G2 — DAX device mapping and per-slice audio routing ──
// MainWindow glue for the two controllers kept from the fork
// (src/gui/mainwindow/DaxController.*, AudioRoutingController.*). The DAX
// bridge lifecycle itself stays in MainWindow_DigitalModes.cpp
// (startDax()/stopDax()), which calls into DaxController at marked points.

#include "MainWindow.h"

#include "mainwindow/AudioRoutingController.h"
#include "mainwindow/DaxController.h"

#include <QAction>
#include <QMenu>

namespace AetherSDR {

DaxController* MainWindow::daxController()
{
    if (!m_daxCtl) {
        m_daxCtl = new DaxController(*this);
    }
    return m_daxCtl;
}

AudioRoutingController* MainWindow::audioRoutingController()
{
    if (!m_audioRoutingCtl) {
        m_audioRoutingCtl = new AudioRoutingController(*this);
    }
    return m_audioRoutingCtl;
}

void MainWindow::buildForkAudioMenu(QMenu* settingsMenu)
{
    // Creating the routing controller also wires its re-apply triggers
    // (connect, slice add/remove, DAX channel change). It stays idle until a
    // SliceAudioRoute_* setting exists.
    AudioRoutingController* routing = audioRoutingController();

    QAction* sliceRoutingAction = settingsMenu->addAction("Slice Audio Routing…");
    connect(sliceRoutingAction, &QAction::triggered, routing,
            &AudioRoutingController::showSliceAudioRoutingDialog);

#ifdef Q_OS_MACOS
    // Device-mapped DAX backend selection and channel → device mapping.
    QAction* daxDevicesAction = settingsMenu->addAction("DAX Audio Devices…");
    connect(daxDevicesAction, &QAction::triggered, this, [this] {
        daxController()->showDaxDeviceMappingDialog();
    });
#endif
}

void MainWindow::shutdownForkAudio()
{
    // Give back the radio-side mutes that "not on main output" routes hold,
    // while the command connection is still up.
    if (m_audioRoutingCtl) {
        m_audioRoutingCtl->restoreSliceRoutingMutes();
    }
}

} // namespace AetherSDR
