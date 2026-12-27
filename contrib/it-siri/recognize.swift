// recognize FILE: prints what an audio file says, by macOS 26's on-device recognizer (US English's model must be
// installed; nothing leaves the Mac and no microphone is used). ffmpeg first makes a WAV of the Ogg Speex or Opus the guest sends.
//   swiftc -parse-as-library -O -o recognize recognize.swift
import AVFAudio
import Speech

@main struct Recognize {
    static func main() async throws {
        let wav = FileManager.default.temporaryDirectory.appending(path: "it-siri-\(getpid()).wav")
        defer { try? FileManager.default.removeItem(at: wav) }
        let ffmpeg = Process()
        ffmpeg.executableURL = URL(filePath: "/usr/bin/env")
        ffmpeg.arguments = ["ffmpeg", "-v", "error", "-y", "-i", CommandLine.arguments[1], wav.path]
        try ffmpeg.run()
        ffmpeg.waitUntilExit()

        let transcriber = SpeechTranscriber(locale: Locale(identifier: "en_US"), preset: .transcription)
        let analyzer = SpeechAnalyzer(modules: [transcriber])
        async let text = transcriber.results.reduce(into: "") { $0 += String($1.text.characters) }
        if let end = try await analyzer.analyzeSequence(from: AVAudioFile(forReading: wav)) {
            try await analyzer.finalizeAndFinish(through: end)
        } else {
            await analyzer.cancelAndFinishNow()
        }
        print(try await text.trimmingCharacters(in: .whitespacesAndNewlines))
    }
}
