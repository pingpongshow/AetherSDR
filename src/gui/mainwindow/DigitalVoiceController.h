#pragma once

#include "core/DigitalVoiceEngine.h"

#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QString>

#include <atomic>

class QThread;
class QTimer;

namespace AetherSDR {

class DigitalVoiceDialog;
class MainWindow;
class SliceModel;

// Fork feature: "FreeDV / Digital Voice" dialog and the classic codec2 FreeDV
// voice modes (700D / 700E / 1600 / 700C, FreeDvEngine).
//
// RADE V1 is NOT run here. Upstream owns RADE end to end
// (MainWindow::activateRADE / deactivateRADE in MainWindow_DigitalModes.cpp:
// engine, end-of-over callsign, PTT hold, FreeDV Reporter). When the dialog
// asks for RADE this controller just calls those; it only adds the dialog's
// status mirror and the dialog's "TX callsign" override for the EOO frame.
//
// One digital voice engine at a time: RADE and a codec2 mode are mutually
// exclusive (activating either tears the other down).
//
// A QObject child of the window that reaches window state through `friend`.
class DigitalVoiceController : public QObject {
public:
    explicit DigitalVoiceController(MainWindow& mw);
    ~DigitalVoiceController() override;

    DigitalVoiceDialog* showDigitalVoiceDialog();

    void activateDigitalVoice(int sliceId, DigitalVoiceMode mode);
    void deactivateDigitalVoice();
    // True while a codec2 FreeDV engine (not RADE) is running.
    bool codec2Active() const { return m_dvSliceId >= 0 && m_dvEngine != nullptr; }
    // Called by MainWindow::activateRADE() before RADE takes the slice/TX path.
    void deactivateCodec2();
    // Slice lifecycle / shutdown hooks (MainWindow_ForkTools.cpp).
    void handleSliceRemoved(int id);
    void shutdownDigitalVoice();

private:
    QString txCallsign() const;
    void activateCodec2(int sliceId, DigitalVoiceMode mode);
    bool ensureDaxChannel(SliceModel* s);
    void syncTransmitDax(bool dvOwnsTx);
    void setVfoIndicator(int sliceId, bool active);
    void refreshDialogState();
    void attachRadeToDialog();

    MainWindow& m_mw;
    QPointer<DigitalVoiceDialog> m_dvDialog;
    QTimer* m_dialogSyncTimer{nullptr};

    // codec2 engine; lives on m_dvThread.
    DigitalVoiceEngine* m_dvEngine{nullptr};
    QThread*            m_dvThread{nullptr};
    int                 m_dvSliceId{-1};
    DigitalVoiceMode    m_dvMode{DigitalVoiceMode::None};
    // Slice state saved on activation and restored on deactivation.
    bool                m_dvPrevMute{false};
    QString             m_dvPrevMode;
    int                 m_dvPrevFilterLo{0};
    int                 m_dvPrevFilterHi{0};
    int                 m_dvPrevDaxChannel{-1};
    std::atomic<int>    m_dvDaxChannel{0};       // channel held as DaxConsumer::Rade (read on engine thread)
    bool                m_dvHoldsTransmitDax{false};
    QMetaObject::Connection m_dvModeConn;
    QMetaObject::Connection m_dvDaxConn;
    QMetaObject::Connection m_dvTxSliceConn;
    QMetaObject::Connection m_dvMoxConn;
    QMetaObject::Connection m_dvPttIntentConn;
    // RADE engine the dialog is currently mirroring (identity only).
    QPointer<QObject>   m_dialogRadeEngine;
};

} // namespace AetherSDR
