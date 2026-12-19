#pragma once
#include <mftransform.h>
#include <wil/com.h>
#include <cstdint>
#include <functional>
#include <span>

// Synchronous, single-apartment encoder. Output is consumed before each call returns.
// Failures propagate to the writer thread's HRESULT boundary.
class Mp3Encoder final
{
public:
    using WriteBytes = std::function<void(std::span<const uint8_t>)>;

    Mp3Encoder(const WAVEFORMATEX& source, WriteBytes write);
    Mp3Encoder(const Mp3Encoder&) = delete;
    Mp3Encoder& operator=(const Mp3Encoder&) = delete;

    void Write(std::span<const uint8_t> data);
    void Drain();

private:
    void Encode(IMFSample* pcm);
    void WriteOutput(IMFSample* encoded);

    WriteBytes m_write;
    wil::com_ptr<IMFTransform> m_encoder;
    wil::com_ptr<IMFTransform> m_converter;
    DWORD m_sourceRate;
    uint64_t m_sourceFrames = 0;
    DWORD m_rate;
    WORD m_channels;
    WORD m_stride;
    uint64_t m_encodedFrames = 0;

    // The Windows transform may split an MPEG frame across output buffers.
    uint8_t m_header[4]{};
    size_t m_headerBytes = 0;
    size_t m_payloadRemaining = 0;
    uint64_t m_mpegFrames = 0;
};
