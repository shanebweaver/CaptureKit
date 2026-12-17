using CaptureKit.Abstractions;
using FluentAssertions;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Runtime.InteropServices;
using Windows.Media.Editing;
using Windows.Storage;

namespace CaptureKit.Windows.Tests;

[TestClass]
[TestCategory("AudioIntegration")]
public sealed class AudioRecordingIntegrationTests
{
    [TestInitialize]
    public void RequireEndpoint()
    {
        if (Environment.GetEnvironmentVariable("CAPTUREKIT_RUN_AUDIO_INTEGRATION_TESTS") != "1")
        {
            Assert.Inconclusive("Enable audio integration on a desktop with a Windows audio endpoint.");
        }
        AudioRecordingInteropTests.RequireRecordingDll();
    }

    [TestMethod]
    [DataRow(AudioRecordingFormat.Wav)]
    [DataRow(AudioRecordingFormat.Mp3)]
    public async Task MutedEndpoint_RecordsOriginalFramesAcrossPauseAndPublishesOnStop(AudioRecordingFormat format)
    {
        var directory = Directory.CreateTempSubdirectory("CaptureKit-");
        bool mp3 = format == AudioRecordingFormat.Mp3;
        string path = Path.Combine(directory.FullName, mp3 ? "录音.MP3" : "录音.wav");
        try
        {
            // Use the real Windows endpoint with desktop audio muted and no microphone.
            var options = new AudioCaptureOptions(path, CaptureAudio: false) { Format = format };
            using var session = (IRecordedAudioCaptureSession)new AudioCaptureService().CreateSession(options);
            var blocks = new ConcurrentQueue<(long First, uint Count, uint Rate, bool Silent)>();
            session.SampleRecorded += (_, args) =>
            {
                var sample = args.SampleData;
                var bytes = new byte[checked((int)(sample.NumFrames * sample.BlockAlign))];
                Marshal.Copy(sample.DataPointer, bytes, 0, bytes.Length);
                byte silence = sample.BitsPerSample == 8 ? (byte)128 : (byte)0;
                blocks.Enqueue((sample.FirstFrame, sample.NumFrames, sample.SampleRate,
                    bytes.Length > 0 && bytes.All(b => b == silence)));
            };

            session.Start();
            await WaitForAudio(() => blocks.Count >= 10);
            session.Pause();
            int paused = blocks.Count;
            await Task.Delay(125);
            blocks.Count.Should().Be(paused);
            session.SetAudioInputVolume(50);
            session.SetAudioInputSource(null);
            session.SetAudioCaptureEnabled(false);
            session.Resume();
            await WaitForAudio(() => blocks.Count >= paused + 10);
            if (mp3) File.Exists(path).Should().BeFalse();
            session.Stop().FilePath.Should().Be(path);
            long frames = 0;
            uint rate = blocks.First().Rate;
            foreach (var block in blocks)
            {
                block.Silent.Should().BeTrue();
                block.Rate.Should().Be(rate);
                block.First.Should().Be(frames);
                frames += block.Count;
            }
            using var reader = new BinaryReader(File.OpenRead(path));
            if (mp3)
            {
                double seconds = frames / (double)rate;
                VerifyMp3(reader, seconds);
                var file = await StorageFile.GetFileFromPathAsync(path);
                var track = await BackgroundAudioTrack.CreateFromFileAsync(file);
                track.OriginalDuration.TotalSeconds.Should().BeApproximately(seconds, 0.12);
            }
            else
            {
                VerifyWav(reader);
            }
        }
        finally
        {
            File.Delete(path);
            directory.Delete();
        }
    }

    [TestMethod]
    public void V2Wav_AcceptsExplicitFormatAndPreservesTheLegacyWaveContainer()
    {
        var directory = Directory.CreateTempSubdirectory("CaptureKit-");
        string path = Path.Combine(directory.FullName, "explicit.WaV");
        try
        {
            var options = new NativeAudioCaptureOptionsV2(new AudioCaptureOptions(path, CaptureAudio: false)
            {
                Format = AudioRecordingFormat.Wav,
            });
            NativeInterop.StartAudioRecordingV2(in options).EnsureSuccess();
            NativeInterop.StopAudioRecording().EnsureSuccess();
            using var reader = new BinaryReader(File.OpenRead(path));
            VerifyWav(reader);
        }
        finally
        {
            File.Delete(path);
            directory.Delete();
        }
    }

    private static void VerifyWav(BinaryReader reader)
    {
        reader.ReadBytes(4).Should().Equal("RIFF"u8.ToArray());
        reader.ReadUInt32().Should().Be((uint)reader.BaseStream.Length - 8);
        reader.ReadBytes(4).Should().Equal("WAVE"u8.ToArray());
    }

    [TestMethod]
    public async Task Mp3_CancelDisposeAndFailedStopAllowANewRecording()
    {
        var directory = Directory.CreateTempSubdirectory("CaptureKit-");
        string path = Path.Combine(directory.FullName, "cancel.mp3");
        try
        {
            var options = new AudioCaptureOptions(path, CaptureAudio: false) { Format = AudioRecordingFormat.Mp3 };
            using var session = (IRecordedAudioCaptureSession)new AudioCaptureService().CreateSession(options);
            int count = 0;
            session.SampleRecorded += (_, _) => Interlocked.Increment(ref count);
            File.WriteAllText(path, "existing");
            Action start = session.Start;
            start.Should().Throw<CaptureRecorderException>();
            File.ReadAllText(path).Should().Be("existing");
            File.Delete(path);
            session.Start();
            await WaitForAudio(() => Volatile.Read(ref count) >= 10);
            session.Cancel();
            directory.EnumerateFileSystemInfos().Should().BeEmpty();

            count = 0;
            session.Start();
            await WaitForAudio(() => Volatile.Read(ref count) >= 10);
            File.WriteAllText(path, "competing file");
            Action stop = () => session.Stop();
            stop.Should().Throw<CaptureRecorderException>();
            File.ReadAllText(path).Should().Be("competing file");
            File.Delete(path);

            count = 0;
            session.Start();
            await WaitForAudio(() => Volatile.Read(ref count) >= 10);
            session.Dispose();
            directory.EnumerateFileSystemInfos().Should().BeEmpty();
        }
        finally
        {
            File.Delete(path);
            directory.Delete();
        }
    }

    private static async Task WaitForAudio(Func<bool> ready)
    {
        var timer = Stopwatch.StartNew();
        while (!ready() && timer.Elapsed < TimeSpan.FromSeconds(5)) await Task.Delay(20);
        ready().Should().BeTrue("the muted loopback endpoint should deliver timed silence");
    }

    private static void VerifyMp3(BinaryReader reader, double seconds)
    {
        int samples = 0, rate = 0;
        while (reader.BaseStream.Position < reader.BaseStream.Length)
        {
            byte[] header = reader.ReadBytes(4);
            header.Should().HaveCount(4);
            header[0].Should().Be(0xff);
            (header[1] & 0xfe).Should().Be(0xfa);
            (header[2] >> 4).Should().Be(11, "192 kbps MPEG-1 Layer III");
            int frameRate = new[] { 44100, 48000, 32000, 0 }[(header[2] >> 2) & 3];
            if (rate == 0) rate = frameRate;
            frameRate.Should().Be(rate).And.BePositive();
            reader.BaseStream.Position += 144 * 192000 / rate + ((header[2] >> 1) & 1) - 4;
            samples += 1152;
        }
        reader.BaseStream.Position.Should().Be(reader.BaseStream.Length);
        (samples - seconds * rate).Should().BeInRange(-1, 3 * 1152);
    }
}
