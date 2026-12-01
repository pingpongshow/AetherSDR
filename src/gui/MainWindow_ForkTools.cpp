// Fork (G1): glue between upstream's MainWindow and the three fork feature
// controllers kept from the fork's src/gui/mainwindow/ split:
//
//   DigitalModesController   Mode menu + RTTY/PSK/HF-Fax/SSTV/FT8-native/
//                            time-station/2G-ALE tool windows
//   DigitalVoiceController   "FreeDV / Digital Voice" dialog + codec2 FreeDV
//   StationToolsController   logbook/contest/uploads/SO2R, rotator,
//                            waterfall/IQ recordings, CW skimmer
//
// Everything here is a MainWindow:: member declared in the "Fork: G1" block of
// MainWindow.h. Upstream code calls in at five places only: buildMenuBar()
// (buildForkMenus), the constructor (createForkControllers), closeEvent()
// (shutdownForkControllers), setActiveSlice() (forkActiveSliceChanged) and
// activateRADE() (forkStopCodec2DigitalVoice).

#include "MainWindow.h"

#include "mainwindow/DigitalModesController.h"
#include "mainwindow/DigitalVoiceController.h"
#include "mainwindow/StationToolsController.h"
#include "models/SliceModel.h"

#include <QAction>
#include <QMenu>
#include <QMenuBar>

namespace AetherSDR {

void MainWindow::ensureForkControllers()
{
    if (!m_digitalModesCtl) {
        m_digitalModesCtl = new DigitalModesController(*this);
    }
    if (!m_digitalVoiceCtl) {
        m_digitalVoiceCtl = new DigitalVoiceController(*this);
    }
    if (!m_toolsCtl) {
        m_toolsCtl = new StationToolsController(*this);
    }
}

void MainWindow::createForkControllers()
{
    ensureForkControllers();

    // Needs the applet panel (ROT applet), the spot queue (submitSpot) and the
    // fork WSJT-X UDP server ("QSO logged" → logbook), all built before this.
    m_toolsCtl->createRotator();
    m_toolsCtl->createCwSkimmer();
    m_toolsCtl->createLogbook();

    // A codec2 FreeDV slice that is closed must stop its engine.
    connect(&m_radioModel, &RadioModel::sliceRemoved, m_digitalVoiceCtl, [this](int id) {
        m_digitalVoiceCtl->handleSliceRemoved(id);
    });
}

void MainWindow::buildForkMenus(QMenu* toolsMenu, QMenu* profilesMenu, QMenu* windowMenu)
{
    // buildMenuBar() runs before buildUI(); the controllers are plain QObject
    // children with no wiring in their constructors, so they can exist now.
    ensureForkControllers();

    // ── Mode menu (fork): digital-mode tool windows. Placed where the fork had
    // it, between Settings and Profiles. ──
    auto* modeMenu = new QMenu(QStringLiteral("&Mode"), this);
    if (profilesMenu) {
        menuBar()->insertMenu(profilesMenu->menuAction(), modeMenu);
    } else {
        menuBar()->addMenu(modeMenu);
    }
    m_digitalModesCtl->buildModeMenu(modeMenu);

    // ── Log menu (fork): logbook + contest quick entry. ──
    auto* logMenu = new QMenu(QStringLiteral("&Log"), this);
    if (windowMenu) {
        menuBar()->insertMenu(windowMenu->menuAction(), logMenu);
    } else {
        menuBar()->addMenu(logMenu);
    }
    auto* logbookAction = logMenu->addAction(QStringLiteral("Logbook..."));
    logbookAction->setMenuRole(QAction::NoRole);
    connect(logbookAction, &QAction::triggered, this, [this] {
        if (m_toolsCtl) {
            m_toolsCtl->showLogbook();
        }
    });
    auto* quickAction = logMenu->addAction(QStringLiteral("Quick Log Entry"));
    quickAction->setMenuRole(QAction::NoRole);
    connect(quickAction, &QAction::triggered, this, [this] {
        if (m_toolsCtl) {
            m_toolsCtl->focusLogQuickEntry();
        }
    });

    // ── Tools menu: fork station tools (the fork had these under Settings;
    // upstream's Tools menu is where operator tools live now). ──
    if (toolsMenu) {
        toolsMenu->addSeparator();
        auto* recordingsAction = toolsMenu->addAction(QStringLiteral("Recordings (Waterfall / IQ)..."));
        recordingsAction->setMenuRole(QAction::NoRole);
        connect(recordingsAction, &QAction::triggered, this, [this] {
            if (m_toolsCtl) {
                m_toolsCtl->showRecordingPanel();
            }
        });
        auto* skimmerAction = toolsMenu->addAction(QStringLiteral("CW Skimmer..."));
        skimmerAction->setMenuRole(QAction::NoRole);
        connect(skimmerAction, &QAction::triggered, this, [this] {
            if (m_toolsCtl) {
                m_toolsCtl->showCwSkimmerPanel();
            }
        });
    }
}

void MainWindow::shutdownForkControllers()
{
    // Digital-mode tools first: they unkey any transmission they own in their
    // close handlers, which must run while RadioModel and the audio engine
    // still exist.
    if (m_digitalModesCtl) {
        m_digitalModesCtl->closeAllTools();
    }
    if (m_digitalVoiceCtl) {
        m_digitalVoiceCtl->shutdownDigitalVoice();
    }
    if (m_toolsCtl) {
        // Recorder / skimmer slots are DirectConnection from the network
        // thread; detach them before the pan stream is torn down.
        m_toolsCtl->shutdownRecording();
        m_toolsCtl->shutdownCwSkimmer();
    }
}

void MainWindow::forkActiveSliceChanged(SliceModel* slice)
{
    if (m_digitalModesCtl) {
        m_digitalModesCtl->setActiveSliceOnTools(slice);
    }
    if (m_toolsCtl) {
        m_toolsCtl->setLogbookActiveSlice(slice);
    }
}

void MainWindow::forkStopCodec2DigitalVoice()
{
    if (m_digitalVoiceCtl && m_digitalVoiceCtl->codec2Active()) {
        m_digitalVoiceCtl->deactivateCodec2();
    }
}

} // namespace AetherSDR
