#pragma once
#include "automix/spectrum.h"
#include "domain/playback/playback_types.h"
#include <array>
#include <atomic>
#include <tuple>
#include <vector>

namespace cirrus::media
{
// Single writer (the sink callback), single reader (the engine's tick). Each owns one
// private block. Exchanging indices with the ring hands off complete windows without
// copying them again or waiting for the reader, even if the writer laps it.
class AudioVisualizer final
{
  public:
    explicit AudioVisualizer(int sampleRate);

    // Owner thread. Starting a new capture invalidates even an in-flight callback.
    void setEnabled(bool on);
    [[nodiscard]] domain::PlaybackSpectrum take();

    // Audio thread. Read the generation before filling the sink's buffer; copy the final
    // interleaved stereo samples afterwards. No FFT, waiting, allocation or Qt calls here.
    [[nodiscard]] unsigned generation() const
    {
        return m_generation.load(std::memory_order_acquire);
    }
    void add(unsigned generation, const float* stereo, qsizetype frames);

  private:
    struct Block {
        unsigned generation = 0;
        unsigned sequence = 0;
        std::vector<float> samples;
    };
    using Peaks = std::array<float, std::tuple_size_v<domain::PlaybackSpectrum>>;
    void accumulate(const Block& block, Peaks& peaks);

    // A 100 ms tick normally spans two or three windows. Keep room for timer jitter.
    static constexpr unsigned kHistory = 4;
    std::array<Block, kHistory + 2> m_blocks;
    std::array<std::atomic<unsigned>, kHistory> m_slots;
    std::atomic<unsigned> m_published{0};
    std::atomic<unsigned> m_generation{0};
    // Writer only.
    unsigned m_write = kHistory;
    qsizetype m_filled = 0;
    // Reader only.
    unsigned m_read = kHistory + 1;
    unsigned m_taken = 0;
    unsigned m_serial = 0;
    automix::Spectrum m_fft;
    std::vector<float> m_frame, m_power;
    std::array<int, std::tuple_size_v<domain::PlaybackSpectrum> + 1> m_edges{};
};
} // namespace cirrus::media
