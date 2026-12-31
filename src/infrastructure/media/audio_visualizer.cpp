#include "audio_visualizer.h"
#include <algorithm>
#include <bit>
#include <cmath>

namespace cirrus::media
{
static_assert(std::atomic<unsigned>::is_always_lock_free);

AudioVisualizer::AudioVisualizer(int sampleRate)
    // About 30–60 ms, including on high-rate outputs. One FFT per channel per window.
    : m_fft(int(std::clamp(std::bit_floor(unsigned(sampleRate / 16)), 512u, 8192u))),
      m_frame(size_t(m_fft.size())), m_power(size_t(m_fft.bins()))
{
    Q_ASSERT(sampleRate > 0);
    for (auto& block : m_blocks)
        block.samples.resize(2 * m_frame.size());
    for (unsigned i = 0; i < kHistory; ++i)
        m_slots[i].store(i, std::memory_order_relaxed);
    // Logarithmic from 45 Hz to 16 kHz (or Nyquist). At the low end keep at least
    // one distinct bin per band rather than repeating the same bass bar.
    const double top = std::min(16000.0, sampleRate * 0.5);
    int first = 1; // skip DC
    for (size_t i = 0; i < m_edges.size(); ++i) {
        const double hz = 45 * std::pow(top / 45, double(i) / (m_edges.size() - 1));
        m_edges[i] = std::clamp(int(std::lround(hz * m_fft.size() / sampleRate)), first,
                                m_fft.bins());
        first = std::min(m_edges[i] + 1, m_fft.bins());
    }
}

void AudioVisualizer::setEnabled(bool on)
{
    m_taken = m_published.load(std::memory_order_acquire);
    m_generation.store(on ? ++m_serial : 0, std::memory_order_release);
}

void AudioVisualizer::add(unsigned generation, const float* stereo, qsizetype frames)
{
    if (!generation)
        return;
    const auto size = qsizetype(m_blocks[m_write].samples.size() / 2);
    while (frames > 0) {
        auto& block = m_blocks[m_write];
        if (block.generation != generation) {
            block.generation = generation;
            m_filled = 0;
        }
        const auto n = std::min(frames, size - m_filled);
        std::copy_n(stereo, 2 * n, block.samples.data() + 2 * m_filled);
        stereo += 2 * n;
        frames -= n;
        m_filled += n;
        if (m_filled == size) {
            const auto sequence = m_published.load(std::memory_order_relaxed);
            block.sequence = sequence;
            auto& slot = m_slots[sequence % kHistory];
            m_write = slot.exchange(m_write, std::memory_order_acq_rel);
            m_published.store(sequence + 1, std::memory_order_release);
            m_filled = 0;
        }
    }
}

domain::PlaybackSpectrum AudioVisualizer::take()
{
    domain::PlaybackSpectrum levels{};
    const auto capture = generation();
    const auto end = m_published.load(std::memory_order_acquire);
    if (!capture || end == m_taken)
        return levels;
    if (end - m_taken > kHistory)
        m_taken = end - 1; // after a blocked event loop show only the latest complete window
    Peaks peaks{};
    while (m_taken != end) {
        const auto sequence = m_taken++;
        auto& slot = m_slots[sequence % kHistory];
        m_read = slot.exchange(m_read, std::memory_order_acq_rel);
        const auto& block = m_blocks[m_read];
        // A wrap during this tick can replace a slot after the end snapshot.
        if (block.sequence == sequence && block.generation == capture)
            accumulate(block, peaks);
    }
    // Convert power to display levels once per tick, not per channel and window.
    for (size_t i = 0; i < peaks.size(); ++i) {
        if (peaks[i] > 0 && std::isfinite(peaks[i])) {
            const float db = 10 * std::log10(peaks[i]);
            const float level = std::clamp(1 + db / 72, 0.f, 1.f);
            levels[i] = quint8(std::lround(255 * level));
        }
    }
    return levels;
}

void AudioVisualizer::accumulate(const Block& block, Peaks& peaks)
{
    // Keep the stronger channel in each band: adding left and right first would hide
    // sounds that are out of phase. Spectrum scales a full-scale sine to 0 dB.
    for (int channel = 0; channel < 2; ++channel) {
        for (size_t i = 0; i < m_frame.size(); ++i)
            m_frame[i] = block.samples[2 * i + size_t(channel)];
        m_fft.power(m_frame.data(), m_power.data());
        for (size_t i = 0; i < peaks.size(); ++i)
            for (int bin = m_edges[i]; bin < m_edges[i + 1]; ++bin)
                peaks[i] = std::max(peaks[i], m_power[size_t(bin)]);
    }
}
} // namespace cirrus::media
