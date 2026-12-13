# Loudness & Clipping Auditor

Loudness & Clipping Auditor measures caller-supplied PCM or the decoded audio stream from one selected local media file. It reports gated integrated loudness using ITU-R BS.1770-5, loudness range using EBU Tech 3342, per-channel RMS and sample/true peaks, channel RMS spread, and signal-level clipping indicators. These results describe decoded samples; they cannot prove whether an analog or encoded source clipped.

## Local compressed media

The CLI accepts the selected media bytes with `--source media`. The desktop workspace offers **FFmpeg media** as a source. Both read one bounded local file into memory and hand those exact bytes to FFmpeg through a private memory-backed reader. The decoder does not open URL protocols or secondary container references. A playlist or container that points to another file is rejected when FFmpeg requests secondary I/O. A network-backed filesystem mounted as an ordinary local path may still be indistinguishable from local storage to the operating system.

FFmpeg's linked demuxers and software decoders determine which compressed audio codecs and media containers are available. For video containers, the auditor selects FFmpeg's best audio stream. It measures audio only; it does not decode video frames. There is no codec re-encoding and no sample-rate conversion. The report includes the detected container, codec, sample rate, channel layout, frame count, packet count, and whether the selected audio stream reached clean decoder EOF.

The decoder preserves the selected channel order and accepts only these exact channel-ID sequences:

| Reported layout | Accepted channel IDs, in output order |
| --- | --- |
| Mono | FC |
| Stereo | FL, FR |
| 3.0 | FL, FR, FC |
| 3.1 | FL, FR, FC, LFE |
| Quad | FL, FR, BL, BR or FL, FR, SL, SR |
| 5.0 | FL, FR, FC, BL, BR or FL, FR, FC, SL, SR |
| 5.1 | FL, FR, FC, LFE, BL, BR or FL, FR, FC, LFE, SL, SR |

The back and side surround pairs are kept in their decoded positions and reported as the auditor's Ls/Rs channels. Unsupported, unspecified, ambisonic, custom-unrecognized, or changing channel layouts fail rather than being guessed, downmixed, or reordered. The CLI's optional `--layout` for media is a consistency check only; it does not modify the detected layout.

Input bytes are limited to 64 MiB. Decoded output is capped at 192 MiB of interleaved little-endian float32 PCM, 8 million frames, 10 minutes, and 1 million demuxed packets; the first reached limit stops the operation. The supported sample rate is 8,000–192,000 Hz. Cancellation is checked during container reads, packet processing, frame conversion, and sample copying. If FFmpeg reports a corrupt packet/frame, decoding fails, or clean EOF is not reached, the decoder returns no sample buffer and no partial loudness report.

## PCM and WAVE

`--source wave` supports the existing bounded RIFF/WAVE integer PCM and IEEE-float formats. Select the exact channel order with `--layout`; channel count alone is not enough to infer a speaker layout. WAVE_FORMAT_EXTENSIBLE is not supported by this path.

`--source raw` accepts interleaved caller-described PCM. Specify `--sample-format` (`u8`, `s16le`, `s24le`, `s32le`, `f32le`, or `f64le`), `--sample-rate`, and `--layout`. The default PCM analysis byte cap remains 64 MiB; the larger decoded-media allowance is used only for samples returned by the bounded media decoder.

## CLI examples

Decode the selected compressed file or a video file's best audio stream:

```sh
nudglet media loudness ./recording.flac --source media --json
nudglet media loudness ./screen-recording.mp4 --source media --layout stereo
```

Measure WAVE or raw PCM using the explicit layout:

```sh
nudglet media loudness ./mix.wav --source wave --layout 5.1 --json
nudglet media loudness ./samples.pcm --source raw --sample-format s16le --sample-rate 48000 --layout stereo
```

`--max-input-bytes` can lower the compressed or PCM source-file limit. The decoded output, frame, duration, and packet hard limits cannot be raised.

## Limits and interpretation

The linked FFmpeg build may not include a decoder for every codec/container. Streams with more than six channels, unsupported speaker positions, ambiguous layouts, changing channel metadata, marked-corrupt packets/frames, or truncated decode errors are rejected. FFmpeg can conceal some bitstream defects without marking a packet/frame corrupt; a clean decoder EOF is the strongest coverage signal this path can report, not a codec conformance or bit-perfect guarantee.

The auditor uses a four-phase true-peak estimate. Its 4× oversampling grid reaches the 192 kHz reference only at 48 kHz and above. At lower rates the report identifies that the reference grid was not met. A clipped waveform may have no surviving exact full-scale plateau, and a peak above full scale can come from decoded floating-point samples; neither observation proves what happened before encoding.
