#include "pch.h"
#include "CppUnitTest.h"
#include "WindowsAudioSinkWriterFactory.h"
#include "MediaFoundationLifecycleManager.h"
#include "Mp3Encoder.h"
#include "TemporaryMp3.h"
#include <algorithm>
#include <ks.h>
#include <ksmedia.h>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <wil/resource.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CaptureInteropTests
{
    namespace
    {
        void Check(HRESULT hr)
        {
            Assert::AreEqual(S_OK, hr);
        }

        WAVEFORMATEX Pcm(DWORD rate, WORD channels, WORD bits = 16)
        {
            const auto stride = static_cast<WORD>(channels * (bits / 8));
            return { WAVE_FORMAT_PCM, channels, rate, rate * stride, stride, bits, 0 };
        }

        std::unique_ptr<IAudioSinkWriter> NewWriter()
        {
            auto writer = WindowsAudioSinkWriterFactory().CreateSinkWriter(AudioRecordingFormat::Mp3);
            Assert::IsNotNull(writer.get(), L"MP3 must have a dedicated writer.");
            return writer;
        }

        // Parse the file independently of the writer and of the Windows decoder.
        void VerifyFrames(const TemporaryMp3& file, DWORD rate, WORD channels, double seconds)
        {
            std::ifstream input(file.path, std::ios::binary);
            const auto size = std::filesystem::file_size(file.path);
            uint64_t offset = 0;
            size_t count = 0;
            while (offset < size)
            {
                input.seekg(offset);
                unsigned char header[4]{};
                Assert::IsTrue(!!input.read(reinterpret_cast<char*>(header), sizeof(header)));
                Assert::IsTrue(header[0] == 0xff && (header[1] & 0xfe) == 0xfa, L"MPEG-1 Layer III");
                Assert::IsTrue((header[2] >> 4) == 11, L"192 kbps");
                const DWORD rates[] = { 44100, 48000, 32000, 0 };
                Assert::AreEqual(rate, rates[(header[2] >> 2) & 3]);
                Assert::IsTrue((header[3] >> 6 == 3) == (channels == 1));
                offset += 144 * 192000 / rate + ((header[2] >> 1) & 1);
                ++count;
            }
            Assert::IsTrue(count > 0 && offset == size, L"Only complete frames");
            const double extra = count * 1152.0 - seconds * rate;
            Assert::IsTrue(extra >= -1 && extra < 3 * 1152, L"Bound the codec delay and frame padding");
        }

        void VerifyTone(const TemporaryMp3& file, DWORD rate, WORD channels, double seconds, bool markers)
        {
            wil::com_ptr<IMFSourceReader> reader;
            Check(MFCreateSourceReaderFromURL(file.path.c_str(), nullptr, reader.put()));
            constexpr DWORD audio = MF_SOURCE_READER_FIRST_AUDIO_STREAM;
            wil::com_ptr<IMFMediaType> type;
            Check(MFCreateMediaType(type.put()));
            Check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
            Check(type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM));
            Check(reader->SetCurrentMediaType(audio, nullptr, type.get()));
            Check(reader->GetCurrentMediaType(audio, type.put()));
            Assert::IsTrue(MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0) == rate);
            Assert::IsTrue(MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_NUM_CHANNELS, 0) == channels);
            Assert::IsTrue(MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_BITS_PER_SAMPLE, 0) == 16);

            int first = -1, last = -1, frame = 0;
            int active = 0;
            for (;;)
            {
                DWORD flags = 0;
                wil::com_ptr<IMFSample> sample;
                Check(reader->ReadSample(audio, 0, nullptr, &flags, nullptr, sample.put()));
                Assert::IsFalse(flags & MF_SOURCE_READERF_ERROR);
                if (sample)
                {
                    wil::com_ptr<IMFMediaBuffer> buffer;
                    Check(sample->ConvertToContiguousBuffer(buffer.put()));
                    BYTE* data = nullptr;
                    DWORD length = 0;
                    Check(buffer->Lock(&data, nullptr, &length));
                    auto unlock = wil::scope_exit([&] { buffer->Unlock(); });
                    Assert::IsTrue(length % (2 * channels) == 0);
                    for (DWORD i = 0; i < length / 2; i += channels, ++frame)
                    {
                        if (std::abs(int(reinterpret_cast<short*>(data)[i])) > 3000)
                        {
                            if (first < 0) first = frame;
                            last = frame;
                            ++active;
                        }
                    }
                }
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            }
            Assert::IsTrue(first >= 0 && first < 2 * 1152, L"Missing or delayed tone");
            if (markers) Assert::IsTrue(active < static_cast<int>(rate), L"Preserve the silent interval");
            Assert::IsTrue(std::abs(last - first + 1 - seconds * rate) < rate * 0.002,
                L"Tone span must be within 2 ms of its original duration, including the final packet");
        }

        struct DecoderScope
        {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            wil::unique_couninitialize_call com{ SUCCEEDED(hr) };
            MediaFoundationLifecycleManager mf;

            DecoderScope()
            {
                Assert::IsTrue(SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE);
                Check(mf.GetInitializationResult());
            }
        };

        void RecordTone(WAVEFORMATEX& format, DWORD frames, DWORD outputRate, WORD outputChannels,
            bool markers = false)
        {
            TemporaryMp3 file;
            auto writer = NewWriter();
            const auto rate = format.nSamplesPerSec;
            const auto channels = format.nChannels;
            const auto width = format.wBitsPerSample / 8;
            const bool floating = format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                    reinterpret_cast<WAVEFORMATEXTENSIBLE&>(format).SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
            HRESULT hr = E_FAIL;
            const bool initialized = writer->Initialize(file.path.c_str(), &format, &hr);
            Check(hr);
            Assert::IsTrue(initialized);
            for (DWORD n = 0; n < frames;)
            {
                const DWORD count = (std::min)(n % 2 ? 997UL : 479UL, frames - n);
                std::vector<uint8_t> packet(count * format.nBlockAlign);
                for (DWORD i = 0; i < count; ++i)
                {
                    if (markers && n + i >= rate / 10 && n + i < frames - rate / 10) continue;
                    const auto value = static_cast<float>(0.6 * std::sin(880 * std::numbers::pi * (n + i) / rate));
                    for (WORD channel = 0; channel < channels; ++channel)
                    {
                        // Only the center carries sound in 5.1. Simply dropping channels must fail.
                        if (channels > 2 && channel != 2) continue;
                        auto* destination = packet.data() + (i * channels + channel) * width;
                        if (floating)
                        {
                            memcpy(destination, &value, sizeof(value));
                        }
                        else
                        {
                            const auto pcm = static_cast<int32_t>(value * 2147483647.0);
                            memcpy(destination, reinterpret_cast<const uint8_t*>(&pcm) + 4 - width, width);
                            if (width == 1) *destination ^= 0x80;
                        }
                    }
                }
                // Discontinuous wall time must not affect the recorded stream.
                Check(writer->WriteAudioSample(packet, n * 100000LL));
                n += count;
            }

            Assert::IsFalse(std::filesystem::exists(file.path));
            Check(writer->Finalize());
            Check(writer->Finalize());
            const double seconds = double(frames) / rate;
            VerifyFrames(file, outputRate, outputChannels, seconds);
            VerifyTone(file, outputRate, outputChannels, seconds, markers);
        }
    }

    TEST_CLASS(Mp3SinkWriterTests)
    {
    public:
        TEST_METHOD(DrainPreservesShortClipsAndFinalPacketsAtAllSixProfiles)
        {
            DecoderScope decoder;
            for (DWORD rate : { 32000UL, 44100UL, 48000UL })
            {
                for (WORD channels : { 1, 2 })
                {
                    for (DWORD frames : { rate / 100, 3457UL, rate + 73, rate * 10 + 73 })
                    {
                        auto format = Pcm(rate, channels);
                        RecordTone(format, frames, rate, channels);
                    }
                }
            }
        }

        TEST_METHOD(ConvertsCaptureFormatsAndDrainsResamplerBeforeEncoder)
        {
            DecoderScope decoder;
            for (WORD bits : { 8, 16, 24, 32 })
            {
                auto format = Pcm(22050, 1, bits);
                RecordTone(format, 22123, 44100, 1);
            }

            auto audio = Pcm(48000, 2, 32);
            audio.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            RecordTone(audio, 480, 48000, 2);

            WAVEFORMATEXTENSIBLE mix{};
            mix.Format = Pcm(96000, 6, 32);
            mix.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            mix.Format.cbSize = sizeof(mix) - sizeof(mix.Format);
            mix.Samples.wValidBitsPerSample = 32;
            mix.dwChannelMask = KSAUDIO_SPEAKER_5POINT1;
            mix.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
            RecordTone(mix.Format, 96073, 44100, 2);

            mix.Format = Pcm(48000, 2, 32);
            mix.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            mix.Format.cbSize = sizeof(mix) - sizeof(mix.Format);
            mix.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
            RecordTone(mix.Format, 48073, 48000, 2);
            mix.Samples.wValidBitsPerSample = 24;
            mix.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
            RecordTone(mix.Format, 48073, 48000, 2);
        }

        TEST_METHOD(ResamplingPreservesDistantMarkersSeparatedBySilence)
        {
            DecoderScope decoder;
            auto format = Pcm(96000, 2, 32);
            format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            RecordTone(format, 60 * 96000 + 73, 44100, 2, true);
        }

        TEST_METHOD(StreamingWritesBeforeStopAndPropagatesDrainFailures)
        {
            DecoderScope media;
            const auto format = Pcm(48000, 2);
            for (bool onDrain : { true, false })
            {
                bool draining = false;
                size_t written = 0;
                const HRESULT full = HRESULT_FROM_WIN32(ERROR_DISK_FULL);
                Mp3Encoder encoder(format, [&](std::span<const uint8_t> bytes)
                {
                    if (draining == onDrain) THROW_HR(full);
                    written += bytes.size();
                });

                const std::vector<uint8_t> silence(format.nAvgBytesPerSec);
                HRESULT failure = S_OK;
                try
                {
                    encoder.Write(silence);
                    Assert::IsTrue(written > 0, L"Encoder must emit bytes while recording");
                    draining = true;
                    encoder.Drain();
                }
                catch (const wil::ResultException& e)
                {
                    failure = e.GetErrorCode();
                }
                Assert::AreEqual(full, failure);
                Assert::IsTrue(draining == onDrain);
            }
        }

        TEST_METHOD(CancellationErrorsAndAbandonmentLeaveNoFiles)
        {
            TemporaryMp3 file;
            auto format = Pcm(48000, 2);
            const std::vector<uint8_t> packet(format.nAvgBytesPerSec);
            {
                auto writer = NewWriter();
                Assert::IsTrue(writer->Initialize(file.path.c_str(), &format));
                Check(writer->WriteAudioSample(packet, 0));
                Assert::IsFalse(std::filesystem::is_empty(file.directory));
                Assert::IsFalse(std::filesystem::exists(file.path));
                Assert::AreEqual(HRESULT_FROM_WIN32(ERROR_CANCELLED), writer->Discard());
                Assert::IsTrue(FAILED(writer->Finalize()));
            }
            Assert::IsTrue(std::filesystem::is_empty(file.directory));
            {
                auto writer = NewWriter();
                Assert::IsTrue(writer->Initialize(file.path.c_str(), &format));
                Check(writer->WriteAudioSample(packet, 0));
            }
            Assert::IsTrue(std::filesystem::is_empty(file.directory));
            {
                auto writer = NewWriter();
                Assert::IsTrue(writer->Initialize(file.path.c_str(), &format));
                Check(writer->WriteAudioSample(packet, 0));
                Assert::AreEqual(E_INVALIDARG, writer->WriteAudioSample({ packet.data(), 3 }, 0));
                Assert::AreEqual(E_INVALIDARG, writer->Finalize());
            }
            Assert::IsTrue(std::filesystem::is_empty(file.directory));
            {
                auto writer = NewWriter();
                Assert::IsTrue(writer->Initialize(file.path.c_str(), &format));
                Assert::IsTrue(FAILED(writer->Finalize()), L"No empty recordings");
            }
            Assert::IsTrue(std::filesystem::is_empty(file.directory));
        }

        TEST_METHOD(ExistingAndCompetingTargetsAreNeverOverwritten)
        {
            TemporaryMp3 file;
            auto format = Pcm(44100, 1);
            auto writer = NewWriter();
            Assert::IsTrue(writer->Initialize(file.path.c_str(), &format));
            const std::vector<uint8_t> packet(44100);
            Check(writer->WriteAudioSample(packet, 0));
            std::ofstream(file.path, std::ios::binary) << "keep";
            const HRESULT hr = writer->Finalize();
            Assert::IsTrue(FAILED(hr));
            Assert::AreEqual(hr, writer->Finalize());

            auto next = NewWriter();
            Assert::IsFalse(next->Initialize(file.path.c_str(), &format));
            std::string contents;
            std::ifstream(file.path, std::ios::binary) >> contents;
            Assert::IsTrue(contents == "keep");
            std::filesystem::remove(file.path);
            Assert::IsTrue(std::filesystem::is_empty(file.directory));
        }

        TEST_METHOD(InvalidInputsAreRejectedWithoutOutput)
        {
            TemporaryMp3 file;
            auto writerBeforeStart = NewWriter();
            Assert::IsTrue(FAILED(writerBeforeStart->Finalize()));
            auto wrongExtension = file.directory / "audio.wav";
            auto valid = Pcm(44100, 2);
            Assert::IsFalse(writerBeforeStart->Initialize(wrongExtension.c_str(), &valid));
            Assert::IsTrue(std::filesystem::is_empty(file.directory));

            auto reject = [&](WAVEFORMATEX format)
            {
                auto writer = NewWriter();
                HRESULT hr = S_OK;
                Assert::IsFalse(writer->Initialize(file.path.c_str(), &format, &hr));
                Assert::IsTrue(FAILED(hr));
                Assert::IsTrue(std::filesystem::is_empty(file.directory));
            };
            reject(Pcm(44100, 6)); // missing channel mask
            reject(Pcm(0, 2));
            reject(Pcm(44100, 0));
            auto format = Pcm(48000, 2);
            format.nBlockAlign = 1;
            reject(format);
            format = Pcm(44100, 2);
            format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            reject(format);
            format.wFormatTag = WAVE_FORMAT_MPEGLAYER3;
            reject(format);
            Assert::IsNull(WindowsAudioSinkWriterFactory().CreateSinkWriter(
                static_cast<AudioRecordingFormat>(42)).get());
        }
    };
}
