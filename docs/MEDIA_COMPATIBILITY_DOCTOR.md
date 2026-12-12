# Media Compatibility Doctor

`media compatibility FILE --target mp4|webm` reads bounded container metadata and returns a stream inventory with explicit available, unavailable, and unsupported fields. Its recommendation is limited to no change, container remuxing, converting selected streams, or requesting an external probe. It never decodes or changes the input.

## Container coverage

- MP4 and QuickTime inspect bounded box trees, track descriptions, codec configuration records, audio fields, subtitle formats, and average frame timing from sample tables.
- AVI inspects bounded stream headers and supported format metadata.
- RIFF/WAVE inspects format chunks, sample rate, channel count, mapped speaker positions, and PCM bit depth.
- Matroska and WebM inspect bounded EBML Segment and Tracks elements. Track type, selected CodecIDs, DefaultDuration, pixel dimensions, audio sampling frequency, channels, bit depth, and selected AVC, HEVC, AV1, and AAC codec-private records are supported.
- MPEG transport streams inspect bounded 188-byte packets, reassemble current PAT/PMT sections, validate PSI CRCs, and identify supported stream types and selected codec registration descriptors. Program number and elementary PID are included in the report. For each mapped elementary PID, the inspector samples at most 64 KiB of transport payload beginning with the first observed PES start, stopping at the next PES start or the sample bound. It reads codec headers from that bounded sample for AAC ADTS, MPEG-1/2 audio, MPEG-1/2 video sequence headers, and Annex-B AVC sequence parameter sets. MPEG video sequence headers establish coded dimensions and a nominal frame-rate code only; they do not establish display aspect ratio, presentation cadence, or decoded output properties. The inspector does not decode audio or video packets, scan later PES packets, or infer subtitle language.

The EBML reader maps these video CodecIDs: AVC, HEVC, AV1, VP8, VP9, MPEG-4 ASP, Theora, and uncompressed video. It maps AAC, Opus, Vorbis, FLAC, MP2/MP3, AC-3/E-AC-3, TrueHD, DTS, PCM, IEEE float, ALAC, and WavPack audio, plus SRT, SSA/ASS, WebVTT, and PGS subtitles. Unknown IDs are reported as unsupported. Codec configuration is parsed only for AVC, HEVC, AV1, and AAC; other CodecPrivate payloads are not interpreted. MPEG-TS stream types map MPEG-1/2 video, MPEG-4 Visual, AVC, HEVC, MPEG-1/2 audio, AAC/LATM, AC-3, E-AC-3, and DTS; registration and DVB subtitle descriptors identify selected additional codecs. The reader reports container metadata and does not establish that a codec can be decoded or played on a target device.

## Limits and interpretation

Input size, track count, container depth, and elements or chunks examined are configurable within fixed maximums. MPEG transport streams must contain complete 188-byte packets; malformed sync/header/adaptation framing, PAT/PMT section framing, or PSI checksums are input errors. PES sampling is limited to packets within the configured transport-packet scan and to 64 KiB per mapped PID. If a supported header is absent from the captured first PES sample, its corresponding property remains unavailable. Cancellation is checked during container traversal. Reaching a scan limit is reported as truncated or unavailable inventory rather than a complete scan. Invalid element framing is an input error.

Recommendations are compatibility heuristics based on the target preset and fields that this inspector can read. They do not verify a decoder, device profile, licensing constraints, or output quality. MP4 frame rate is derived from average sample timing and may not represent variable presentation cadence. Matroska/WebM frame rate is derived from `DefaultDuration` where present. MPEG-TS properties come from the selected stream-type descriptors or the supported headers in the bounded first PES sample; they do not represent a full-stream timing analysis or decoded-media measurements.

The CLI and native workspace hide raw media payloads. The report contains parsed metadata and bounded explanations, not encoded sample bytes.
