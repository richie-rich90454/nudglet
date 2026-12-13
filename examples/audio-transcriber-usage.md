# Audio Transcriber

The CLI adapter uses only the optional local whisper.cpp engine. Select a model file that is
already on the device; the command does not download models or contact a service. Audio is read
from the selected file under the configured input limit, then decoded from the explicitly declared
media type.

```text
nudglet audio transcribe ./interview.wav --model ./models/ggml-small.bin --media-type audio/wav --language en-US --format srt --output ./interview.srt
nudglet audio transcribe ./meeting.m4a --model ./models/ggml-small.bin --media-type audio/mp4 --language auto --format json
```

The `--output` path must be new; existing files are never replaced. Without `--output`, the
transcript is written to standard output. Coverage, requested and detected languages, and provider
disclosure are written to standard error. If the optional engine is not installed at build time,
the command reports that local recognition is unsupported. The core API also accepts explicitly
configured external adapters, but the CLI does not configure or select external providers.

Supported media types are `audio/aac`, `audio/flac`, `audio/mp3`, `audio/mpeg`, `audio/mp4`,
`audio/ogg`, `audio/opus`, `audio/wav`, `audio/wave`, `audio/webm`, and `audio/x-flac`, subject to
the codecs included in the local FFmpeg build. The local Whisper adapter does not perform speaker
diarization, so speaker IDs are reported as unavailable.
