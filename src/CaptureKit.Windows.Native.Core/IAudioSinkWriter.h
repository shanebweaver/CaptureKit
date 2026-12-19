#pragma once
#include <cstdint>
#include <span>
#include <mmreg.h>

class IAudioSinkWriter
{
public:
    virtual ~IAudioSinkWriter() = default;

    virtual bool Initialize(const wchar_t* outputPath, WAVEFORMATEX* audioFormat, long* outHr = nullptr) = 0;
    virtual long WriteAudioSample(std::span<const uint8_t> data, int64_t timestamp) = 0;
    // Drain and close before reporting success. Only S_OK means the file is complete.
    virtual long Finalize() = 0;
    // Legacy WAV writes directly. A staged writer can abandon its pending file.
    virtual long Discard() { return Finalize(); }
};
