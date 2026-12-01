#pragma once

#include <QObject>
#include <QPointer>

class QAction;
class QActionGroup;
class QMenu;

namespace AetherSDR {

class MainWindow;
class SliceModel;
class HfFaxDialog;
class PskDialog;
class RttyDialog;
class SstvDialog;
class WeakSignalDialog;
class WwvDialog;
class Ale2gDialog;

// Fork feature: the "Mode" menu and its mutually exclusive digital-mode tool
// windows (RTTY terminal, PSK, HF-Fax, SSTV, native FT8/FT4/JT65/WSPR, time
// stations, 2G ALE).
//
// A QObject child of the window that reaches window state through `friend`.
// RX audio for every tool comes from RadioModel::rxDemodAudioReady (upstream's
// normalized RX bus), fanned out here as the 24 kHz stereo float32 blocks the
// fork decoders expect. Transmit goes through ModemTxSession (each dialog owns
// one), i.e. upstream's TxCoordinator producer path.
class DigitalModesController : public QObject {
public:
    explicit DigitalModesController(MainWindow& mw);

    HfFaxDialog* showHfFaxDialog();
    PskDialog* showPskDialog();
    RttyDialog* showRttyDialog();
    SstvDialog* showSstvDialog();
    WeakSignalDialog* showWeakSignalDialog();
    WwvDialog* showWwvDialog();
    Ale2gDialog* showAle2gDialog();
    void closeAllTools();
    // Populates the fork's Mode menu (the menu itself is created and placed
    // by MainWindow::buildForkMenus()).
    void buildModeMenu(QMenu* modeMenu);
    void setActiveSliceOnTools(SliceModel* s);

private:
    void closeExclusiveDigitalMode(QAction* action);
    void closeExclusiveDigitalModesExcept(QAction* keepAction);
    void openExclusiveDigitalMode(QAction* action);
    void setExclusiveDigitalModeChecked(QAction* action, bool checked);
    void feedRxAudio(const QByteArray& pcm24kStereo);
    bool anyAudioToolOpen() const;

    MainWindow& m_mw;

    QPointer<HfFaxDialog> m_hfFaxDialog;
    QPointer<PskDialog> m_pskDialog;
    QPointer<RttyDialog> m_rttyDialog;
    QPointer<SstvDialog> m_sstvDialog;
    QPointer<WeakSignalDialog> m_weakSignalDialog;
    QPointer<WwvDialog> m_wwvDialog;
    QPointer<Ale2gDialog> m_ale2gDialog;
    QActionGroup*    m_exclusiveDigitalModeGroup{nullptr};
    QAction*         m_modeRttyAction{nullptr};
    QAction*         m_modePskAction{nullptr};
    QAction*         m_modeHfFaxAction{nullptr};
    QAction*         m_modeSstvAction{nullptr};
    QAction*         m_modeWeakSignalAction{nullptr};
    QAction*         m_modeWwvAction{nullptr};
    QAction*         m_modeAle2gAction{nullptr};
};

} // namespace AetherSDR
