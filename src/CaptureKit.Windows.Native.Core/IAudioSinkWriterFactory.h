#pragma once
#include "AudioRecordingConfig.h"
#include "IAudioSinkWriter.h"
#include <memory>

class IAudioSinkWriterFactory
{
public:
    virtual ~IAudioSinkWriterFactory() = default;

    virtual std::unique_ptr<IAudioSinkWriter> CreateSinkWriter(AudioRecordingFormat format) = 0;
};
