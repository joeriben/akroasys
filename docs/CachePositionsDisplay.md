# CachePositionsDisplay

**Purpose**: Displays cache take activity during neural inference, replacing waveform cards when cache is full. Shows 16 voice states with peak-waveform strips (left third) and voice-specific metrics (right two-thirds).

## Public API
- `setPositions(strips)` - Sets cache take waveform data
- `setVoiceState(voice, cur, prev, crossfading)` - Updates voice state metrics
- `setMasterIndex(idx)` - Updates master cache take index
- `paint()` - Renders cached state images
- `resized()` - Updates layout proportions

## Architecture
Part of T5ynth's GUI for monitoring inference cache states. The left third shows 16 cache take waveform strips (active/muted), while the right two-thirds displays voice-specific metrics. It integrates with SynthPanel's 30Hz timer to update from processor state without direct audio thread access. All rendering uses pre-cached images for efficiency.
