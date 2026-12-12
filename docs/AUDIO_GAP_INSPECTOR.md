# Audio Silence & Gap Inspector

`media audio-gaps FILE` and the desktop Audio Silence & Gap Inspector analyze a selected local audio file for silence, long internal gaps, low-volume runs, adjacent-window RMS changes, repeated sample windows, and (where safe) leading or trailing trim suggestions. The tool reads files locally and never changes the source.

## Input formats

The analyzer parses these uncompressed sample layouts directly:

- Classic RIFF/WAVE PCM: unsigned 8-bit and signed little-endian 16-, 24-, and 32-bit samples.
- Classic RIFF/WAVE IEEE float: little-endian 32- and 64-bit samples.
- WAVE_FORMAT_EXTENSIBLE with the PCM or IEEE-float subformat GUID. Integer samples may use fewer valid bits than their container width when the valid samples are left-aligned as specified by WAVE.
- Big-endian RIFX/WAVE with supported PCM or IEEE-float samples.
- RF64/WAVE with a bounded `ds64` chunk and a single bounded data chunk. Size-table overrides for chunks other than `data` are not supported.

Other selected media is decoded through the existing memory-backed FFmpeg audio decoder. Decoder availability depends on the linked FFmpeg build. The decoder selects the best audio stream and accepts exact mono, stereo, 3.0, 3.1, quad, 5.0, or 5.1 layouts. It does not downmix or reorder channels. Playlist or container references that request secondary file or network I/O are rejected.

## Bounds and cancellation

The input is limited to 32 MiB. The compressed-media path additionally limits decoded PCM to 192 MiB and 8 million frames, duration to 10 minutes, and demuxed packets to 1 million. The analyzer also bounds findings, repeat candidates and groups, repeat comparisons, and source bytes considered by repeat scans. Cancellation is checked during FFmpeg reads, sample analysis, and repeat scanning. An incomplete or corrupt media decode returns no partial report.

For compressed media, the report identifies the detected container and source codec. Signal analysis uses the decoder's interleaved float32 PCM output. Repeated-segment findings compare exact bytes in that analyzed sample buffer; for compressed media those are decoded PCM bytes, not original encoded packets.

## Trim behavior

The analyzer does not encode or re-encode audio. It offers the existing new-file trim output only for supported classic RIFF/WAVE sample data and safe WAVE_FORMAT_EXTENSIBLE PCM/float inputs. Trim export is unavailable for decoded compressed media, RIFX, and RF64 because the current writer cannot preserve those source containers safely. Export also verifies that the supplied bytes are exactly the bytes used for the analysis, so a stale trim preview cannot be applied to a different file with the same size. Any available trim is written to a newly created path; an existing file is never replaced.

## Unsupported cases

The linked FFmpeg build may lack a decoder for a selected codec, or the stream may use an unsupported channel layout, sample rate, or malformed/truncated data. Such cases return an explicit error without a partial report. Unsupported RIFX extensible GUIDs, RF64 size-table overrides for non-data chunks, multiple WAVE format/data chunks, invalid sample framing, and unsupported WAVE sample subformats are rejected or passed to FFmpeg when the format is a decodable compressed stream.

The findings describe signal-level measurements. A silence or low-volume finding does not identify speech, intent, or semantic importance; repeated decoded samples do not prove perceptual duplication.
