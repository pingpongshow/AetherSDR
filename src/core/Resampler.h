#pragma once

#include <QByteArray>
#include <memory>
#include <vector>
#include <cstdint>

namespace r8b { class CDSPResampler; }

namespace AetherSDR {

// High-quality sample rate converter using r8brain-free-src (MIT).
// Wraps r8b::CDSPResampler24 with float32 ↔ double conversion.
//
// Each instance handles one fixed rate ratio. Create separate instances
// for upsample and downsample paths.
//
// Thread safety: NOT thread-safe. Use one instance per thread/path.

class Resampler {
public:
    // maxBlockSamples: max mono samples per process() call
    // reqTransBand: transition band in percent of Nyquist (default 2.0 = ~950 taps; 45.0 = ~42 taps)
    Resampler(double srcRate, double dstRate, int maxBlockSamples = 4096, double reqTransBand = 2.0);

    // Named filter profiles.
    //  HighQuality:     the default above (r8brain CDSPResampler24, 2 %
    //                   transition band, 180 dB stop band). Transparent, but
    //                   at 8 kHz the linear-phase filter holds back ~297 ms
    //                   per stage.
    //  LowLatencyVoice: 10 % transition band, 100 dB stop band. Pass band to
    //                   90 % of the lower Nyquist (3.6 kHz at 8 kHz, 7.2 kHz
    //                   at 16 kHz) — ample for FreeDV/RADE modem signals
    //                   (< 3 kHz) and 16 kHz speech; ~16 ms per stage at
    //                   8 kHz, ~8 ms at 16 kHz (resampler_rate_test).
    enum class Profile { HighQuality, LowLatencyVoice };
    Resampler(double srcRate, double dstRate, int maxBlockSamples, Profile profile);
    ~Resampler();

    // Resample mono float32 PCM. Returns resampled mono float32.
    QByteArray process(const float* in, int numSamples);

    // Reuse caller-owned storage. The returned count is mono float samples.
    // Reserving output before the first call keeps steady-state conversion
    // allocation-free for blocks no larger than maxBlockSamples.
    int process(const float* in, int numSamples, QByteArray& output);

    // Convenience: stereo float32 → mono downsample → resampled mono float32
    QByteArray processStereoToMono(const float* stereoIn, int numStereoFrames);

    // Convenience: mono float32 → resampled → duplicated to stereo float32
    QByteArray processMonoToStereo(const float* monoIn, int numSamples);

    // Convenience: stereo float32 → downmix to mono → resample → duplicate to stereo float32
    QByteArray processStereoToStereo(const float* stereoIn, int numStereoFrames);

    // Discard streaming state and consume startup latency again. Call between
    // independent streams, never from the realtime process callback.
    void reset();

    // Finish one finite stream. Feeds enough silence to expose the delayed
    // samples still held by the linear-phase filter, returns that tail, then
    // resets the converter for the next independent stream.
    QByteArray drain();

    double srcRate() const { return m_srcRate; }
    double dstRate() const { return m_dstRate; }
    Profile profile() const { return m_profile; }

    // Linear-phase signal delay expressed in source-rate samples. prewarm()
    // consumes r8brain's no-output startup interval, but it does not remove
    // this acoustic delay from the converted waveform.
    int groupDelayInputFrames() const noexcept { return m_groupDelayInputFrames; }

private:
    void prewarm();

    double m_srcRate;
    double m_dstRate;
    int    m_maxBlockSamples;
    Profile m_profile{Profile::HighQuality};
    // CDSPResampler24 for HighQuality; the base class carries both profiles.
    std::unique_ptr<r8b::CDSPResampler> m_resampler;
    int m_groupDelayInputFrames{0};
    std::vector<double> m_inBuf;   // float32 → double conversion buffer
};

} // namespace AetherSDR
