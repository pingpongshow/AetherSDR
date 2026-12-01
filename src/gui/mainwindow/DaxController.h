#pragma once

#include <QObject>

namespace AetherSDR {

class MainWindow;
class MacDaxDriver;

// Fork additions to the hosted DAX audio bridge. The bridge lifecycle itself
// (MainWindow::startDax()/stopDax(), MainWindow_DigitalModes.cpp) is upstream's;
// this class only holds what the fork adds on top of it:
//
//   * the device-mapped DAX backend (DAX channels played to / captured from
//     user-selected audio devices such as VB-Cable, BlackHole, Loopback —
//     core/DeviceMappedDax.h, gui/DaxDeviceMappingDialog.h),
//   * first-use install/update of the bundled macOS DAX HAL driver
//     (core/MacDaxDriver.h),
//   * re-deriving AudioEngine's DAX TX mode when the bridge (re)starts.
//
// A QObject child of the window; a friend of MainWindow for startDax()/
// stopDax()/m_daxBridge.
class DaxController : public QObject {
public:
    explicit DaxController(MainWindow& mw);

    // True when this client's TX slice is in a mode whose TX audio comes from
    // DAX (same mode set as MainWindow's updateDaxTxMode()). Used to restore
    // AudioEngine::setDaxTxMode() after a DAX bridge restart.
    bool txSliceUsesDax() const;

#ifdef Q_OS_MACOS
    // Called first thing in MainWindow::startDax(). Makes sure the configured
    // backend can be opened: asks for a device mapping when the device-mapped
    // backend has none, and installs/updates the bundled driver for the native
    // backend. Returns false when DAX must not start now (the caller returns
    // false; after a driver install DAX is started again automatically).
    bool prepareStart();

    // Text for the "could not open" warning after DaxBridge::open() failed.
    QString openFailureText() const;

    // Apply a change made in DaxDeviceMappingDialog to a running bridge.
    void applyDaxDeviceSettings(bool backendChanged);
    void showDaxDeviceMappingDialog();
#endif

private:
    MainWindow& m_mw;

#ifdef Q_OS_MACOS
    bool ensureMacDaxDriver();
    void restartDax();

    MacDaxDriver* m_macDaxDriver{nullptr};   // Qt parent-owned
    bool m_daxDriverUpdateDeclined{false};
#endif
};

} // namespace AetherSDR
