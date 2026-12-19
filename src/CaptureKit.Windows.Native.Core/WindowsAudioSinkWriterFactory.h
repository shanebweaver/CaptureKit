#pragma once
#include "IAudioSinkWriterFactory.h"

class WindowsAudioSinkWriterFactory : public IAudioSinkWriterFactory
{
public:
    WindowsAudioSinkWriterFactory() = default;
    ~WindowsAudioSinkWriterFactory() override = default;

    std::unique_ptr<IAudioSinkWriter> CreateSinkWriter(AudioRecordingFormat format) override;
};
