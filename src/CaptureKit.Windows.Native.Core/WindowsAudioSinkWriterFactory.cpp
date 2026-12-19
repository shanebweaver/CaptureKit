#include "pch.h"
#include "WindowsAudioSinkWriterFactory.h"
#include "WindowsWaveSinkWriter.h"
#include "WindowsMp3SinkWriter.h"

std::unique_ptr<IAudioSinkWriter> WindowsAudioSinkWriterFactory::CreateSinkWriter(AudioRecordingFormat format)
{
    switch (format)
    {
    case AudioRecordingFormat::Wav: return std::make_unique<WindowsWaveSinkWriter>();
    case AudioRecordingFormat::Mp3: return std::make_unique<WindowsMp3SinkWriter>();
    default: return nullptr;
    }
}
