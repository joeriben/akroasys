; DECAY: SELF
; LOUDNESS: pick
; FOLLOWS kfreq: yes, and while the note rings too.
kring   = 100000.0   ; seconds to fall 60 dB beyond what the bridge takes
krefl   = 0.78   ; the bridge's low-pass
kpick   = 0.31   ; where along the wire
kgain   = sqrt(0.31 * (1 - 0.31) / (kpick * (1 - kpick)))
astr    t5pbridge kfreq * koct1, ktrig, kpick, krefl, kring
asig    = astr * 0.7 * kgain * kvol1
