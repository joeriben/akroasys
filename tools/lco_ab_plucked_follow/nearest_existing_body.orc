; DECAY: SELF
; struck once and then left alone -- the note dies on its own and the player's
; envelope cannot hold it up. `refl` is how long it takes.
; LOUDNESS: pick
; moving the pickup moves energy between the strike and the ring, so the two
; meters travel in opposite directions. See the entry.
krefl   = 0.78   ; refl [0.70..0.85]: how long the wire rings on
kpick   = 0.31   ; pick [0.25..0.35]: where along the wire the sound is heard
        if changed2(ktrig) == 1 then    ; icps is i-rate, so without this the wire is
          reinit PLUCKWIRE              ;   struck once when the orchestra is built and
        endif                           ;   never again -- silence at every note played
PLUCKWIRE:
ifq     limit i(kfreq) * i(koct1), 20, 12000   ; before the first note i(kfreq) reads 0,
astr    wgpluck2 0.25, 0.7, ifq, kpick, krefl  ;   and icps 0 asks for a rail so long the
        rireturn                               ;   orchestra stops running in real time
asig    = astr * kvol1                         ; no dcblock on purpose: see the entry