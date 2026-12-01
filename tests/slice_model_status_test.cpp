// Unit tests for SliceModel status application and setter requests for the FM
// options (fm_deviation, fm_tone_burst, dfm_pre_de_emphasis) and tx_ant_list.
// Key names/formats verified against FlexLib Slice.cs and a FLEX-6700 on
// firmware 4.1.5 ("sub slice all" status).
//
// Build: produced by CMake as `slice_model_status_test`. Exit code 0 on all pass.

#include "models/SliceModel.h"
#include "core/backends/ModelControlRequest.h"
#include "core/backends/SliceDelta.h"

#include <QCoreApplication>
#include <QList>
#include <QStringList>

#include <cstdio>
#include <variant>

using AetherSDR::SliceControlRequest;
using AetherSDR::SliceDelta;
using AetherSDR::SliceModel;

namespace {
int g_failures = 0;

void expect(bool ok, const char* what)
{
    if (!ok) {
        ++g_failures;
    }
    std::printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    // Ported to upstream's typed model seam (aetherd RFC 2.3): the Flex wire
    // decode lives in FlexSliceStatus (fm_tone_burst / dfm_pre_de_emphasis /
    // tx_ant_list -> SliceDelta) and the wire encode in FlexModelControls
    // (SliceControlRequest -> "slice set <n> fm_tone_burst=0|1"). This test
    // covers the model half: delta application and typed control requests.

    // ── Status application ────────────────────────────────────────────────
    {
        SliceModel s(0);
        int burstSignals = 0;
        int emphSignals = 0;
        int txAntSignals = 0;
        QObject::connect(&s, &SliceModel::fmToneBurstChanged, [&](bool) { ++burstSignals; });
        QObject::connect(&s, &SliceModel::dfmPreDeEmphasisChanged, [&](bool) { ++emphSignals; });
        QObject::connect(&s, &SliceModel::txAntennaListChanged, [&](const QStringList&) { ++txAntSignals; });

        expect(s.txAntList().isEmpty(), "tx_ant_list empty before status");

        // Values reported by FLEX-6700 fw 4.1.5
        SliceDelta d1;
        d1.fmToneBurst = false;
        d1.fmDeviation = 5000;
        d1.dfmPreDeEmphasis = false;
        d1.txAntennaList = QStringList({"ANT1", "ANT2", "XVTR"});
        s.applyChanges(d1);
        expect(!s.fmToneBurst(), "fm_tone_burst=0 applied");
        expect(!s.dfmPreDeEmphasis(), "dfm_pre_de_emphasis=0 applied");
        expect(s.fmDeviation() == 5000, "fm_deviation=5000 applied");
        expect(s.txAntList() == QStringList({"ANT1", "ANT2", "XVTR"}), "tx_ant_list applied");
        expect(burstSignals == 0 && emphSignals == 0, "no signal when value unchanged");
        expect(txAntSignals == 1, "txAntennaListChanged emitted once");

        SliceDelta d2;
        d2.fmToneBurst = true;
        d2.dfmPreDeEmphasis = true;
        d2.fmDeviation = 2500;
        d2.txAntennaList = QStringList({"ANT1", "ANT2", "XVTR"});
        s.applyChanges(d2);
        expect(s.fmToneBurst(), "fm_tone_burst=1 applied");
        expect(s.dfmPreDeEmphasis(), "dfm_pre_de_emphasis=1 applied");
        expect(s.fmDeviation() == 2500, "fm_deviation=2500 applied");
        expect(burstSignals == 1 && emphSignals == 1, "change signals emitted");
        expect(txAntSignals == 1, "identical tx_ant_list does not re-emit");

        SliceDelta d3;
        d3.txAntennaList = QStringList({"ANT1"});
        s.applyChanges(d3);
        expect(s.txAntList() == QStringList({"ANT1"}), "tx_ant_list update applied");
        expect(txAntSignals == 2, "txAntennaListChanged emitted on change");
    }

    // ── Setter requests ───────────────────────────────────────────────────
    {
        using Field = SliceControlRequest::Field;
        SliceModel s(2);
        QList<SliceControlRequest> reqs;
        QObject::connect(&s, &SliceModel::controlRequested,
                         [&](const SliceControlRequest& r) { reqs << r; });

        s.setFmToneBurst(true);
        s.setFmToneBurst(true);  // no-op
        s.setDfmPreDeEmphasis(true);
        s.setFmToneBurst(false);

        expect(reqs.size() == 3, "one request per effective change");
        expect(reqs.value(0).field == Field::FmToneBurst
                   && std::get<bool>(reqs.value(0).value), "fm tone burst on request");
        expect(reqs.value(1).field == Field::DfmPreDeEmphasis
                   && std::get<bool>(reqs.value(1).value), "dfm pre/de-emphasis on request");
        expect(reqs.value(2).field == Field::FmToneBurst
                   && !std::get<bool>(reqs.value(2).value), "fm tone burst off request");
        expect(reqs.value(0).valid() && reqs.value(1).valid(), "requests are valid");
    }

    std::printf("%s (%d failure%s)\n", g_failures ? "FAILED" : "PASSED",
                g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
