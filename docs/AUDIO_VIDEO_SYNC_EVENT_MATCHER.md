# Audio/Video Synchronization Event Matcher

The core event matcher adds an automatic candidate-event path to the Audio/Video Synchronization
Diagnoser. Its native **Media Files** tab and `media sync-auto` CLI command accept separate local
audio and video selections. The native workflow
workspace reads no more than 64 MiB of audio in cancellable 64 KiB chunks and decodes it with the
existing in-memory FFmpeg audio decoder. It probes and samples video through the existing selected-
file FFmpeg frame decoder, at 250 ms intervals for a maximum of ten minutes and 2,400 frames. Each
decoded RGB frame is reduced to 32 × 32 before matching. Video is limited to 8 GiB; individual
decoded frames are limited to 64 MiB. Both decoders are cancellable. The audio and video sources are
read only; no correction is applied and no output media is written.

The native workflow supplies a 250 ms match tolerance to account for video sampling. Audio samples
are normalized to `[-1, 1]` when the decoder produces values beyond full scale; otherwise their
decoded levels are retained. Audio time begins at the first decoded sample. Video frame timestamps
are normalized by the FFmpeg decoder to the selected video stream's start. Stream start offsets can
therefore affect the measured offset and should be considered when comparing separate files.
The sampled video timestamp sequence is also passed to the diagnoser with the sampling interval as
its expected cadence, so repeated or irregular decoded timestamps can appear as gap/cadence findings.

## Inputs and bounds

- Audio is interleaved floating-point PCM normalized to `[-1, 1]`, with 1–8 channels and a sample
  rate from 8 kHz through 192 kHz. The core accepts at most 20 million samples and ten minutes of
  decoded audio.
- Video is a timestamp-ordered sequence of same-sized RGB24 frames. Timestamps must be strictly
  increasing, each frame is limited to 4 million pixels, total frame pixel work to 32 million
  pixels, and the sequence to 5,000 frames. Gaps over 60 seconds are rejected because they cannot
  support a useful motion-event timing bound.
- Detected event candidates are limited to 1,000 per track. Matching uses at most 128 offset
  candidates. A hard or configured limit violation returns a typed error rather than silently
  truncating the evidence; frame gaps beyond event timing resolution return `unsupported`.
- The call accepts a `std::stop_token`; cancellation is checked during PCM, frame, pixel-sampling,
  and offset work. A cancelled call returns no partial report.

The core matcher caller is responsible for decoding, selecting samples, and normalizing both streams
to a comparable millisecond timeline. The automatic CLI and native workflows decode and normalize
their selected sources, but cannot infer that independently selected files share a clock origin or
repair timestamp discontinuities.

The manual **Manual Evidence** tab remains available for explicitly paired event rows, timestamp
series, and frame-rate metadata. Automatic match quality and per-pair residuals appear on **Event
Matches**; the usual offset/drift findings and correction preview appear on **Diagnosis**. The
automatic path can return a diagnosis with insufficient evidence so that the detected candidates
and their limitations remain visible. Review both tabs before using any suggested correction.

The CLI form is `media sync-auto --audio AUDIO_FILE --video VIDEO_FILE`. It accepts only explicit
paths; outputs never contain source paths, file names, or codec/container labels. Text is the default
report format and `--json` returns structured candidate records, event-pair residuals, coverage,
confidence, ambiguity, findings, and correction suggestions. `--correct audio|video` selects the
correction-preview target. Audio input is capped at 64 MiB, video at 8 GiB, each source duration at
ten minutes, decoded PCM at 20 million samples, candidate counts at 1,000 per track, and video
sampling at 5,000 frames. `--sample-interval-ms` accepts 120–2,000 ms and `--match-tolerance-ms`
accepts 1–1,000 ms. Ctrl+C and SIGTERM request cancellation during reads, decoding, frame sampling,
matching, and diagnosis. Exit status 130 means cancellation; status 1 means the analysis completed
with insufficient or ambiguous event evidence. A successful diagnosis with findings still exits 0.

## Candidate extraction and matching

Audio candidates come from short-window RMS and peak measurements. A candidate must exceed the
configured absolute RMS and peak thresholds and rise above the preceding RMS baseline by the
configured ratio. Nearby detections within the refractory interval collapse to their strongest
window. Video candidates come from sampled mean absolute RGB change between adjacent frames;
nearby motion peaks collapse to the strongest sampled transition.

The matcher votes over candidate video-minus-audio time differences, tests a bounded set of likely
offsets, and pairs events in source order one-to-one within the configured tolerance. The winning
median offset follows the diagnoser sign convention: a positive value means video is later than
audio. Each returned alignment sample carries the match tolerance plus the estimated event timing
uncertainties. Those samples can be supplied to the existing offset and drift diagnoser.

The report includes retained candidate counts, one-to-one matched events, per-track candidate
coverage, a confidence score, and an ambiguity score. Coverage is the matched fraction of detected
candidates; it is not a measure of how many real events exist in the full media. Confidence combines
candidate coverage, event scores, residual precision, and a small-sample penalty. Ambiguity compares
the winning offset with the strongest sufficiently separate alternative. Repeated edits, regular
music beats, periodic flashing, or repeated scene motion can produce a credible but ambiguous
alternate offset; callers should not accept a correction solely from the score.

These are signal heuristics, not semantic event recognition. The native workflow samples video at
250 ms, so shorter motion or flashes can fall between sampled frames. Loud impacts, music beats, speech
bursts, camera movement, cuts, flashes, and exposure changes can create false candidates. A visible
motion transition need not have an audible counterpart, and an audible transient need not produce
visible motion. A missed or extra event can change the winning pairing. Variable frame cadence,
timestamp damage, independent clock drift, or audio/video sampled on unrelated timelines can also
reduce coverage or produce false matches. Review the matched samples and ambiguity before using
offset/drift suggestions.

On Windows, network shares and mapped network drives are rejected. On other systems, a network-
backed mount can appear to be an ordinary local path to the operating system. The selected video
is read through the FFmpeg decoder's restricted local-file protocol; referenced external media is
rejected by that decoder.
