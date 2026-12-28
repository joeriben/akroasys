giT5popened ftgen 0, 0, 8193, -7, 0, 1024, 0.5, 3072, 0, 3072, -0.5, 1024, 0
opcode t5popened, a, kkkkk
  kfreq, ktrig, kpick, krefl, kt60 xin
  iouter = ksmps
  iB     = int(sr / 44100 + 0.5)                       ; sub-block: four samples at 44100 and as long
  iB     = (iB >= 8 ? 32 : (iB >= 4 ? 16 : (iB >= 2 ? 8 : 4)))   ; at every rate, a power of two
  iB     = (iB > iouter ? iouter : iB)
  setksmps iB
  iN     = iouter / iB                                 ; sub-blocks per control period of the caller
  islew  = 1 - exp(-iB / (0.004 * sr))
  im     = 176400 / sr
  iend   = 0.058 * sr                                  ; after this many samples no tap reaches back past a pluck
  aramp  init 0                                        ; 0, 1/iB .. (iB-1)/iB across the sub-block, and
  afirst init 0                                        ;   1 on its first sample: written once, then left
  kn     init 0
  kmade  init 0
  km     init iend                                     ; samples since the pluck, at the sub-block's first one
  kseen  init -1                                       ; the note this wire was last plucked for; -1 = never
  klast  init 0                                        ; the bridge's last output sample
  kdl    init 0
  kdl0   init 1                                        ; the loop's length when it was plucked
  kta    init 2
  kpluck init 0
  if kmade == 0 then
    kj     = 0
    while kj < iB do
           vaset kj / iB, kj, aramp
      kj   = kj + 1
    od
           vaset 1, 0, afirst
    kmade  = 1
  endif
  if kn == 0 then                                      ; the caller's values are new once per control period
    kf     limit kfreq, 20, 12000
    krf    limit krefl, 0.05, 0.98
    ks     = ceil(512 / int(176400 / kf))              ; wgpluck2 at 176400 runs a rail shorter than 512 samples
    krs    = 1 - (1 - krf) / ks                        ;   ks times per sample, with its bridge rescaled to this
    kc     = krs / ((1 - krs) * (1 - krs) * (ks * im) * (ks * im))   ; what that bridge takes per trip, at this engine's rate
    kp     = (2 * kc + 1 - sqrt(4 * kc + 1)) / (2 * kc)              ; and the pole that takes the same: p / (1 - p)^2 = kc
    kb0    = 1 - kp
    krho   = 0.001 ^ (1 / (kf * kt60))
    ka1    = -kp
    kw0    = 2 * $M_PI * kf / sr                       ; the fundamental, radians per sample
    kdlT   = sr / kf - taninv2(kp * sin(kw0), 1 - kp * cos(kw0)) / kw0   ; one period less the bridge's phase delay
    kdlT   limit kdlT, iB + 2, 0.055 * sr
    khalf  limit kpick * 0.5, 0.01, 0.49               ; bridge -> pickup, as a share of the loop
    if ktrig != kseen then                             ; a new note -- or the first pass, which plucks the
      kseen  = ktrig                                   ;   wire as it is built, as `wgpluck2` is: it is
      kdl    = kdlT                                    ;   its length at once
      kdl0   = kdlT
      km     = 0
      kpluck = 1
    endif
  endif
  kn     = (kn + 1) % iN
  kdlp   = kdl                                         ; across the sub-block the lengths run from the
  ktap   = kta                                         ;   last one's to this one's, sample by sample
  kdl    = kdl + (kdlT - kdl) * islew                  ; the length follows the pitch, never jumps
  kta    limit khalf * kdl, 2, kdl - 2
  if kpluck == 1 then                                  ; but a pluck's are there at once
    kdlp   = kdl
    ktap   = kta
  endif
  aw     = aramp + 1 / iB
  adl    = kdlp + (kdl - kdlp) * aw                    ; bridge -> nut -> bridge, in samples
  ata    = ktap + (kta - ktap) * aw                    ; bridge -> pickup
  abuf   delayr 0.06
  atD    deltap3 adl / sr                              ; back at the bridge: nut and bridge both invert
  atA    deltap3 (ata + iB) / sr                       ; at the pickup, on its way to the nut
  atB    deltap3 (adl - ata + iB) / sr                 ; at the pickup, on its way back
  if km < iend then                                    ; while a tap can still reach back past the pluck:
    am     = km + aramp * iB                           ; samples since the pluck
    axD    = am - adl                                  ; and how long after it each tap is reading
    axA    = am - ata - iB
    axB    = am - adl + ata - iB
    alD    deltapi adl / sr                            ; the same three taps on two samples instead of four
    alA    deltapi (ata + iB) / sr
    alB    deltapi (adl - ata + iB) / sr
    kinv   = 1 / kdl0
    avD    tablei axD * kinv, giT5popened, 1, 0, 1       ; before the pluck the line is taken to hold the released
    avA    tablei axA * kinv, giT5popened, 1, 0, 1       ;   shape, laid out at the length it was plucked at and
    avB    tablei axB * kinv, giT5popened, 1, 0, 1       ;   negated as the nut returns it
    ag1    limit axD * 1000000, 0, 1                   ; a tap reads the line once every sample it needs was
    ag3    limit (axD - 1) * 1000000, 0, 1             ;   written after the pluck: two of them one sample
    atD    = atD * ag3 + alD * (ag1 - ag3) - avD * (1 - ag1)   ; in, all four a sample later
    ag1    limit axA * 1000000, 0, 1
    ag3    limit (axA - 1) * 1000000, 0, 1
    atA    = atA * ag3 + alA * (ag1 - ag3) - avA * (1 - ag1)
    ag1    limit axB * 1000000, 0, 1
    ag3    limit (axB - 1) * 1000000, 0, 1
    atB    = atB * ag3 + alB * (ag1 - ag3) - avB * (1 - ag1)
    afb    = atD * krho - afirst * (kpluck * klast * kp / (1 - kp))   ; a pluck starts the bridge from rest
    km     = km + iB
  else                                                 ; after that the wire is on its own
    afb    = atD * krho
  endif
  as     biquad afb, kb0, 0, 0, 1, ka1, 0              ; the bridge: state = state*p + x*(1-p)
         delayw as
  klast  vaget iB - 1, as
  kpluck = 0
  xout   atA - atB                                     ; the wire's displacement at the pickup
endop
