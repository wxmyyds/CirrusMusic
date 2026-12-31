#include "infrastructure/media/audio_visualizer.h"
#include <QtTest>
#include <algorithm>
#include <cmath>
#include <numbers>

using cirrus::domain::PlaybackSpectrum;
using cirrus::media::AudioVisualizer;

namespace
{
constexpr int kRate = 48000;
constexpr int kFrames = 2048;

std::vector<float> tone(double hz, float left, float right, int rate = kRate)
{
    std::vector<float> stereo(2 * kFrames * (rate / kRate));
    for (size_t i = 0; i < stereo.size() / 2; ++i) {
        const float sample = float(std::sin(2 * std::numbers::pi * hz * double(i) / rate));
        stereo[2 * i] = sample * left;
        stereo[2 * i + 1] = sample * right;
    }
    return stereo;
}

int strongest(const PlaybackSpectrum& bars)
{
    return int(std::max_element(bars.begin(), bars.end()) - bars.begin());
}
} // namespace

class AudioVisualizerTest : public QObject
{
    Q_OBJECT
  private slots:
    void frequencyAndGainFollowBothOutputChannels()
    {
        for (const int rate : {48000, 96000}) {
            AudioVisualizer tap(rate);
            tap.setEnabled(true);
            const auto measure = [&](double hz, float left, float right) {
                const auto samples = tone(hz, left, right, rate);
                tap.add(tap.generation(), samples.data(), qsizetype(samples.size() / 2));
                return tap.take();
            };
            const auto bass = measure(140.625, 1, 0);
            const auto mid = measure(937.5, 1, -1); // anti-phase must not disappear
            const auto high = measure(6750, 0, 1);
            QVERIFY(strongest(bass) < 6);
            QCOMPARE(strongest(mid), 12);
            QCOMPARE(strongest(high), 20);
            QVERIFY(bass[size_t(strongest(bass))] >= 254);
            QVERIFY(mid[12] >= 254);
            QVERIFY(high[20] >= 254);
            const auto quiet = measure(937.5, 0.01f, 0);
            QVERIFY(quiet[12] > 105 && quiet[12] < 120); // -40 dB on a 72 dB scale
            QVERIFY(measure(937.5, 0, 0) == PlaybackSpectrum{});
        }
    }

    void partialReadsAndSlowConsumer()
    {
        AudioVisualizer tap(kRate);
        tap.setEnabled(true);
        const auto generation = tap.generation();
        const auto mid = tone(937.5, 1, 1);
        tap.add(generation, mid.data(), kFrames - 1);
        QVERIFY(tap.take() == PlaybackSpectrum{});
        tap.add(generation, mid.data() + 2 * (kFrames - 1), 1);
        QCOMPARE(strongest(tap.take()), 12);
        QVERIFY(tap.take() == PlaybackSpectrum{}); // not replayed on a stall

        const auto high = tone(6750, 1, 1);
        auto batch = mid;
        batch.insert(batch.end(), high.begin(), high.end());
        for (int i = 0; i < 7; ++i)
            tap.add(generation, batch.data(), kFrames * 2);
        QCOMPARE(strongest(tap.take()), 20); // newest complete block, no backlog
    }

    void shortTransientsSurviveUntilTheNextTick()
    {
        AudioVisualizer tap(kRate);
        tap.setEnabled(true);
        const auto bass = tone(140.625, 1, 0);
        const auto high = tone(6750, 0, 1);
        const auto silence = tone(0, 0, 0);
        // At 48 kHz three complete windows can land between consecutive ticks.
        tap.add(tap.generation(), bass.data(), kFrames);
        tap.add(tap.generation(), high.data(), kFrames);
        tap.add(tap.generation(), silence.data(), kFrames);
        const auto peaks = tap.take();
        QVERIFY(*std::max_element(peaks.begin(), peaks.begin() + 6) >= 254);
        QVERIFY(peaks[20] >= 254);
        tap.add(tap.generation(), silence.data(), kFrames);
        QVERIFY(tap.take() == PlaybackSpectrum{});

        tap.add(tap.generation(), high.data(), kFrames);
        tap.setEnabled(true);
        tap.add(tap.generation(), silence.data(), kFrames);
        QVERIFY(tap.take() == PlaybackSpectrum{}); // no peaks across a generation change
    }

    void resetRetiresPendingPartialAndInFlightAudio()
    {
        AudioVisualizer tap(kRate);
        const auto mid = tone(937.5, 1, 1);
        tap.add(tap.generation(), mid.data(), kFrames);
        QVERIFY(tap.take() == PlaybackSpectrum{}); // off by default
        tap.setEnabled(true);
        const auto old = tap.generation();
        tap.add(old, mid.data(), kFrames);
        tap.setEnabled(false);
        QVERIFY(tap.take() == PlaybackSpectrum{});
        tap.setEnabled(true);
        tap.add(old, mid.data(), kFrames); // callback began before the pause
        QVERIFY(tap.take() == PlaybackSpectrum{});
        tap.add(tap.generation(), mid.data(), kFrames / 2);
        tap.setEnabled(true); // a seek or a gapless track change
        tap.add(tap.generation(), mid.data(), kFrames / 2);
        QVERIFY(tap.take() == PlaybackSpectrum{});
        tap.add(tap.generation(), mid.data() + kFrames, kFrames / 2);
        QCOMPARE(strongest(tap.take()), 12);
    }
};

QTEST_GUILESS_MAIN(AudioVisualizerTest)
#include "audio_visualizer_test.moc"
