# Audio Transcriber speaker labels

Speaker grouping is optional and runs only when selected. The desktop Audio Transcriber has an
unchecked **Assign approximate local speaker labels by acoustic features** control. The CLI accepts
`audio transcribe INPUT --model LOCAL_MODEL --diarize`. Both paths run the selected local
whisper.cpp model and keep audio processing on this device.

The adapter extracts bounded MFCC statistics and pitch from each sufficiently long transcript
segment, normalizes those features within the recording, then groups similar segments into stable
`speaker-1`, `speaker-2`, and later labels. It analyzes the mono 16 kHz samples already decoded for
recognition. It does not load another model, access a network, identify a person's name, or infer
identity from an external source.

Labels are coarse segment-level estimates. A single transcript segment gets at most one label, so
a speaker change inside a segment cannot be represented. Short segments, silence, and weak acoustic
matches are left without a label. The maximum is 16 groups and the diarizer accepts at most 20,000
transcript segments in one request. When no segment meets its assignment confidence threshold, the
transcript still renders and the report says that labels were requested but none were assigned.
Treat labels as a listening aid; review them against the recording before using them in a formal
transcript.
