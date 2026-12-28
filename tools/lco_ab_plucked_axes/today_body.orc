; DECAY: SELF
; struck once and then left alone -- the note dies on its own and the player's
; envelope cannot hold it up. `refl` is how long it takes.
; LOUDNESS: pick
; moving the pickup moves energy between the strike and the ring, so the two
; meters travel in opposite directions. See the entry.
; FOLLOWS kfreq: yes, and while the note rings too -- glide, bend, vibrato and the
; pitch LFO move a wire that is already sounding. On the note at refl 0.78.
krefl   = 0.78   ; refl [0.70..0.85]: how long the wire rings on
kpick   = 0.31   ; pick [0.25..0.35]: where along the wire the sound is heard
klag    = (krefl / (1 - krefl) - 0.78 / (1 - 0.78)) / 176400   ; the bridge's delay grows with refl, and the
kfq     = 1 / (1 / (kfreq * koct1) + klag)                     ;   wire is tuned for 0.78: sharp below, flat above
astr    t5ptoday kfq, ktrig, kpick, krefl               ; plucked whenever ktrig changes: at every note-on
asig    = astr * 0.7 * kvol1                           ; no dcblock on purpose: see the entry
