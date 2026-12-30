Modell: claude-opus-5-5; Effort: reasoning_effort 40 (Wert aus der Umgebung dieses Laufs; als „xhigh“ ist er dort nicht ausgewiesen)

# Gegenprüfung 2: Fullscreen-Panels (dritte Fassung, 19.12.2026)

Geprüft wurden der Seitentext (`page3/page_text.txt`), die Zeichnungen in `fs_shots/` und `page3/`, der Code, der sie zeichnet (`fs_panels.py`, `check3.py`, `checks3.json`), und die echten Renders in `ui*/` gegen den Quellcode im Repo. Pfade unter `scratchpad/` meinen `/private/tmp/claude-502/s/628718764831/scratchpad/`.

Reihenfolge: schwerster Befund zuerst.

---

## 1. Das Bild „steps × layers“ stimmt für fünf der sechs Modi nicht mit dem Backend überein

**(a) Was falsch ist.** Laut Seite zeigt das Bild „die Bänder des Codes … jeweils ab dem Übergangsschritt (Vorgabe 0,6 der Schritte)“ und gelb heißt „dort liegt Impuls B an“. Für Step-in und Combo 1–3 stimmt weder der Übergangsschritt noch die Farbe. Für Layer ist die Form des Bandes falsch. Für Combo 3 ist das Band um eine Schicht verschoben.

**(b) Belege.**
- Der Wert 0,6 ist der Default im Backend (`backend/pipe_inference.py:2935–2937`). Das Plugin schickt aber immer einen eigenen Wert, gekoppelt an den Regler: `req.injectionTransitionAt = juce::jlimit(0.05f, 0.95f, 0.5f - 0.45f * t); req.latePhaseAlpha = t;` (`src/gui/PromptPanel.cpp:3888–3889`, auf den Draht gelegt in `src/inference/PipeInference.cpp:1098–1099`). Dabei ist `t` die Reglerstellung 0..1 (`lateMixForMode`, `PromptPanel.cpp:3826`). Gezeichnet ist der Regler auf 0,60. Daraus folgt `transition_at` = 0,23, also `transition_step = max(1, round(8·0,23))` = 2 (`pipe_inference.py:3300/3412`). Die späte Phase umfasst damit die Schritte 2–7, sechs von acht. Gezeichnet sind die Schritte 5–7, drei von acht (`fs_panels.py:78`: `first_late = max(1, round(steps * trans))` mit festem `trans=0.6`).
- Die späte Phase ist kein reines B. Sie ist `late_blend = _blend_ab(A, B, la)` mit `la` = 0,6, also die Richtung 0,2·A + 0,8·B (`pipe_inference.py:2939–2945, 3218–3219, 3258`). Gezeichnet ist sie voll gelb, also „B“. Selbst bei Reglerstellung 0 bekommt die Hälfte der Schritte eine 50/50-Mischung mit B. Das Bild hat für diesen Zustand keine Darstellung.
- Layer: Das Gewicht je Block ist ein Sigmoid-Produkt mit `layer_split_smoothness = 2.0` (`pipe_inference.py:2953, 3343–3345`). Für die gezeichnete Zone 6–14 (20 Blöcke) ergibt das w ≈ 0,49 (Schicht 6), 0,60 (7), 0,70 (8), 0,75 (9), 0,78 (10, Maximum), symmetrisch weiter; außerhalb 0,37 (Schicht 5 und 14) und 0,27 (4). Keine Schicht bekommt reines B, und außerhalb der Zone liegt deutlich B an. Gezeichnet ist ein scharfes, rein gelbes Band 6–13 (`fs_panels.py:89`).
- Combo 3: Das Backend maskiert mit `w = 1.0 if (i >= split_start and i < split_end)` bei 7,5/12,5, das sind die Schichten 8–12 (`pipe_inference.py:2973–2974, 3409`). Die Zeichnung prüft `lo*layers <= ly + 0.5 < hi*layers`, das sind die Schichten 7–11 (`fs_panels.py:92`).
- Die Seite ordnet dem Bild außerdem den Satz zu, es zeige, „in welchen Schritten und Schichten Impuls B anliegt“. Die Kopplung von Übergangsschritt und Mischung ist aber der eigentliche Inhalt der Reglerbewegung in diesen Modi, und gerade sie fehlt.

**(c) Was sich ändern müsste.** Das Bild aus denselben Formeln rechnen, die das Plugin schickt: `transition_at(t)`, `late_α(t)`, das Sigmoid-Profil für Layer und die Ganzzahl-Maske `i >= start && i < end` für die Combos. Die Mischung als Farbstufe zwischen Blau und Gelb zeichnen, nicht binär. Den Satz „Vorgabe 0,6“ streichen.

---

## 2. Die Karte POSITION zeigt eine erfundene Geometrie, und ihre Zahlen kommen aus zwei verschiedenen Räumen

**(a) Was falsch ist.** Weder die Lage der Punkte noch der Weg des Reglers ist gerechnet. Die Zeile „Drive / cos A / cos B / Off-plane“ stellt eine projizierte Größe neben unprojizierte gemittelte Größen. In vier der sechs Modi gibt das Backend als „fertigen Vektor“ nur A zurück. Die Behauptung „aus den heute zurückgegebenen Daten rechenbar“ trifft nur auf eine andere Größe zu als die, die die Beschriftung nahelegt.

**(b) Belege.**
- Die Zeichnung setzt den Winkel linear in α (`th(alpha) = 90 - 35 * alpha`, `fs_panels.py:150–151`) und legt in der Mitte eine Delle von 8 % in den Radius (`rho`, Zeile 147–148). Das Backend stellt die Länge im Inneren wieder her (`_blend_ab`, `pipe_inference.py:2602–2630`: „Only the LENGTH is restored, to the poles' own norm“). Außerhalb von ±1 läuft die Richtung asymptotisch gegen ±(B−A), nicht linear im Winkel. Mit dem Winkel, den die Zeichnung selbst zwischen A und B ansetzt (70°, cos ≈ 0,34), liegt α = +2 real rund 19,5° jenseits von B, gezeichnet sind 35°.
- Der weiße Punkt sitzt genau auf dem Weg, obwohl dieselbe Zeichnung „Off-plane 0,21“ meldet und zwei Achsen aktiv sind (+0,40 / −0,25). Ein Vektor außerhalb der Ebene projiziert sich ins Innere des Bogens. Magnitude (bis 5,0, `PluginProcessor.cpp:2132`) skaliert die Länge, und der Kreis hat dafür keinen Platz (fester Radius, `fs_panels.py:141`).
- `embeddingBaseline` ist laut `src/inference/PipeInference.h:166` ausdrücklich „final conditioning **before** DimensionExplorer offsets“. Die Bearbeitung im Dim Explorer direkt darunter bewegt den Punkt also nicht.
- In Step-in, Layer und Combo 1–3 ist der zurückgegebene Baseline-Vektor nur das manipulierte A (`baseline_pooled = _pooled(manipulated, combined_mask)` mit `manipulated = emb_a_manip`, `pipe_inference.py:3225, 3249–3250, 3271–3272`). Die Karte stünde dort bei jeder Reglerstellung auf A.
- Die Projekt-Definition (CLAUDE.md, BLOCKING-Abschnitt zum T5-Oszillator, und `tools/measure_conditioning_drive.py:8–16`) lautet: DRIVE ist ‖proj(cond)‖ über die echten Tokens, DIRECTION ist cos zu jedem Pol „on the same projected tensor“. Die zurückgegebenen Vektoren sind gemittelt und **vor** `to_cond_embed`. Diese Projektion ist Linear→SiLU→Linear (`measure_conditioning_drive.py`, Docstring der Klasse `Conditioning`), also nichtlinear und pro Token. Ein cos auf gemittelten Eingangsvektoren ist deshalb nicht die DIRECTION der Messvorschrift, auch wenn man ihn nachträglich projiziert. Für SAO ist `_pooled` zudem ein naives Mittel über alle Positionen einschließlich der Null-Polster (`pipe_inference.py:3104–3105`). Längen und der Abstand aus der Ebene hängen dann von der Tokenzahl ab.
- Die Seite nennt „Resynth“ unter den Drift-Zielen, die „den Punkt bewegen“. Resynth ist die init_audio-Stärke (`PromptPanel.cpp`, Resynth-Block nach Zeile 3907) und ändert die Konditionierung nicht.
- „0“ heißt auf der Strecke darüber die Mitte zwischen A und B, auf der Karte den Nullvektor, also „unkonditioniert“. „−2“ und „+2“ stehen als Werte von α an geometrischen Orten des Kreises.

**(c) Was sich ändern müsste.** Entweder die Karte streichen, oder eine echte 2-D-Projektion aus den zurückgegebenen Vektoren rechnen, je Modus mit dem tatsächlich wirksamen Vektor (dafür muss das Backend für die Nicht-Linear-Modi mehr zurückgeben). Drive und cos nur nebeneinander zeigen, wenn beide nach der Messvorschrift aus dem projizierten Tensor kommen; das ist Backend-Arbeit und muss so benannt werden. Resynth aus der Liste nehmen. Die Doppelbedeutung von „0“ auflösen.

---

## 3. Dim Explorer und Wellenform bekommen im Fullscreen-Panel weniger Fläche als heute

**(a) Was falsch ist.** BJs Auftrag lautet „erheblich mehr Platz“. Die beiden Felder, auf denen man mit der Maus arbeitet, schrumpfen aber gegenüber dem unveränderten Editor. Die Seite sagt, die große Ansicht des Dim Explorer „geht darin auf“, und nennt die 90 bzw. 75 Pixel, ohne sie mit heute zu vergleichen.

**(b) Belege.**
- Dim Explorer heute bei 1200 × 800: Die Überlagerung ist `getLocalBounds().reduced(40)` abzüglich 40 px Knopfzeile, `reduced(20,10)` (`src/gui/MainPanel.cpp:4874–4891`), dazu Kopfzeile fs = 20 → 28 px und `reduce(4)` (`DimensionExplorer.cpp:404, 623–630`). Das ergibt eine Balkenfläche von rund **1068 × 620 px**. Im Fullscreen-Panel bei 1200 × 780 sind es rund **1180 × 88 px** (gemessen in `fs_shots/t51200.png`, Bereich y ≈ 430–518). Die Höhe, über die ein Offset gezogen wird (`mouseDrag` → `yToValue`, `DimensionExplorer.cpp:659–690`), sinkt damit um den Faktor ≈ 7. Bei 2400 × 1600 sind es heute rund 2268 × 1418 px, im Panel rund 2346 × 210 px. Die Knöpfe Apply + Generate, Undo, Redo, Reset All sind heute 30 px hoch (`MainPanel.cpp:4875`), im Panel so hoch wie die Kopfzeile, 17 px.
- Wellenform, gemessen als dunkle Fläche: Heute bei 1200 die Zeilen 38–132, also **95 px** (`ui_min/t5osc_1200x800.png`), im Panel rund **75 px** (`fs_shots/t51200.png`, y ≈ 548–623). Bei 2400 heute die Zeilen 63–402, also **340 px** (`ui_max/t5osc_2400x1600.png`), im Panel rund **170 px** (`fs_shots/t52400.png`, y ≈ 1090–1260). Bei 1300 heute 84 px, im Panel rund 80 px. Breiter wird die Wellenform, flacher auch.
- Die Overlay-Elemente des Dim Explorer (A/B-Marken je Balken, Hover-Zeile mit `dim / A / B / final / A-B`, `DimensionExplorer.cpp:444–452, 504–532`) kommen in der Zeichnung nicht vor, und die Seite sagt nicht, ob sie bleiben.

**(c) Was sich ändern müsste.** Den Vergleich mit heute in die Seite schreiben. Die Höhenaufteilung so wählen, dass Dim Explorer und Wellenform mindestens die heutige Arbeitsfläche behalten (z. B. Dim Explorer als zuschaltbare eigene Ansicht innerhalb des Panels), oder den Verlust offen als Preis nennen.

---

## 4. Was der Oszillator heute kann und im Panel fehlt oder falsch gezeichnet ist, ohne dass die Seite es sagt

**(a) Was falsch ist.** Die Inventur der Seite („vorhanden“, „Synth-Feld … käme mit ins Panel“, „Was nicht im Panel steht“) ist unvollständig. Mehrere vorhandene Bedienelemente sind falsch gezeichnet.

**(b) Belege.**
- **ENGINE nur im Sampler-Zustand.** Für Wavetable gibt es heute die Bildanzahl, vier Bildgrößen (32/64/128/256), Smooth, AutoScan und eine Scan-Reserve unter der Wellenform. Für Granular gibt es vier Texturen und Stereo (`src/gui/SynthPanel.cpp:3695–3770`, `SynthPanel.h:153–170`). Im Panel ist nichts davon zu sehen, und „Was nicht im Panel steht“ nennt es nicht. Wer im Panel auf Wavetable oder Granular schaltet, erreicht diese Regler erst nach dem Schließen.
- **Wellenformkarte.** Es fehlen der LOCK-Knopf (`WaveformDisplay.h:26–35, 123`, im Render `ui/t5osc_1300x867.png` rechts unten) und der Knopf VOICES mit der Ansicht der Cache-Positionen je Stimme (`SynthPanel.h:65–73`, jüngster Commit bd23f172). Das Ziehen eines Wellenformausschnitts in den Sequencer (`WaveformDisplay.h:40`, `kSequencerOneShotDragDescription`) ist bei offenem Panel nicht möglich, weil der Sequencer verdeckt ist. Auch das sagt die Seite nicht.
- **RESYNTH ist falsch gezeichnet.** Heute ist es eine einzige SliderRow „RESYNTH“, deren Wert bei 0 als Text „Off“ erscheint (Min/Subtle/Medium/Strong/Full, `MainPanel.cpp:1536–1548`), daneben die Knöpfe int/ext. Die Zeichnung macht daraus einen Dreifachschalter „Off | int | ext“ und eine zweite Leiste „Amt“ (`fs_panels.py:330`). Die Seite führt das als „vorhanden“. Dass RESYNTH nur bei SA3 aktiv ist (`PromptPanel.cpp`, `isSA3Model(req.model)` im Resynth-Block), ist nicht gezeichnet.
- **„async“** ist heute ein Knopf, nämlich ein Modus (`MainPanel.h:144–149`, `cacheAsyncBtn`). Gezeichnet ist es als graue Beschriftung (`class="seed"`, `fs_panels.py:329`). **SNAP „0“** ist heute das Zeichen für AUS (⊘, `activeSnapshotIndex` 0 = OFF, `MainPanel.h:194`). „0“ liest sich als Platznummer.
- **Drift-Geist an den Achsen fehlt.** Die Zeichnung setzt DRIFT 2 → Axis 1 mit 20 %. Heute zeichnet `AxesPanel::paint` dafür einen orangen Geisterpunkt auf der Achse (`AxesPanel.cpp:241–262`). In der Achsenzeile des Panels fehlt er.
- **Drift im Modus Layer fehlt.** Dort verschiebt Drift auf A/B das ganze B-Fenster um `alphaOff · ditBlocks/2` (`PromptPanel.cpp:5338–5347`), bei 35 % also um bis zu ±7 Schichten. Im Layer-Bild (`fs_shots/t5layer1300.png`) steht DRIFT 1 auf A/B mit 35 %, an der Strecke aber weder Ring noch Band.
- **Der Kopfknopf „» LRO“** schaltet heute nicht die Ansicht um, er besitzt `engineMode` und wechselt die klingende Engine (`MainPanel.cpp:625`, Tooltip „Switch oscillator mode“; Invariante seit 7e26831f laut Projektgedächtnis). Die Seite führt ihn als Teil des Kopfs. Dass man so das andere Panel nicht ansehen kann, ohne den Klang zu wechseln, steht nicht da.
- **Die LRO-Karte** heißt laut Seite „unverändert, mit mehr Fläche“, gezeichnet sind aber nur HEARD, OPENED, WROTE, RUNNING. Die Karte hat heute zusätzlich THOUGHT (der ungekürzte Denkabsatz), eine Station KNOBS mit den SET-Zeilen des Autors (gesetzt, wartend, verweigert) und REPAIRED mit Versuchszahl (`src/gui/LcoTraceView.h:11–17, 1060–1160`), dazu eine Rückseite mit dem Csound-Code (Klicken und Halten) und das Kopieren per Rechtsklick (Zeilen 38–43, 430–500).
- **Verdeckt und nicht genannt:** die Gesamtlautstärke (`masterVolKnob`, `MainPanel.h:304`, im Render rechts unten „Vol 0.0 dB“). Die Statuszeile hat außer Panic, Kbd, Save, Library und Settings auch Statustext, MIDI-Ausgang, Ext.Clock, Init, Export, Session und Manual (Render-Unterkante). Ob deren Overlays (Settings, Library, Manual) über oder unter dem Panel liegen, sagt die Seite nicht.
- **Zustände, die gar nicht gezeichnet sind:** AudioLDM2 erzwingt Linear (`PromptPanel.cpp:3847–3848`), dann sind die Modusknöpfe und das Schichtenbild ohne Sinn. Bei „no language model“ gibt es keinen Modellnamen (`PromptPanel.h:816`). Ist der Cache voll, erscheint VOICES. Mit Re-Prompt aus bleibt TAGS leer, denn analysiert wird nur im Schleifenschritt (`PromptPanel.cpp:5777`).

**(c) Was sich ändern müsste.** Eine vollständige Liste in die Seite: was mitkommt, mit welchen Zuständen, und was bei offenem Panel nicht erreichbar ist. RESYNTH, async und SNAP so zeichnen, wie sie sind. Für ENGINE alle drei Zustände zeichnen oder die Lücke nennen. Für die LRO-Karte alle sieben Stationen zeigen oder „unverändert“ streichen. Den Engine-Wechsel des Kopfknopfs nennen.

---

## 5. Die Token-Grenze von Stable Audio Open ist falsch angegeben, und der Zähler würde bei SA3 zu wenig zählen

**(a) Was falsch ist.** Die Seite schreibt „256 Tokens bei SA3, 128 bei Stable Audio Open“. Mit den installierten Modellen und dem Ladeweg des Backends sind es bei beiden SAO-Modellen 64. Bei SA3 setzt das Backend vor jeden Impuls ein Modalitätspräfix, das von den 256 abgeht. Das Zählfeld ist ein neues Element, das auf diesen Zahlen steht.

**(b) Belege.** `~/Library/T5ynth/models/stable-audio-open-1.0/model_config.json:51` und `…/stable-audio-open-small/model_config.json:51`: `"max_length": 64`. SAO wird als NativePipeline über `create_model_from_config(model_config)` geladen (`pipe_inference.py:2194–2231`), und `_prepare_native_model_config` schreibt nur `t5_model_name` um (`pipe_inference.py:506–531`). Das projekteigene Messwerkzeug führt `"sao": (…, 64, "zero")` (`tools/measure_conditioning_drive.py:39–41`). SA3: `"max_length": 256` (`…/stable-audio-3-small-music/model_config.json:105`) und dazu das Präfix `prompt_a = _modality_prefix + prompt_a` (`pipe_inference.py:2905–2919`). Für AudioLDM2 gilt 128 (`pipe_inference.py:3653–3654`), das nennt die Seite nicht. Der Kommentar „SA uses fixed 128-token padding“ (`pipe_inference.py:2570`) ist veraltet und vermutlich die Quelle des Irrtums.

**(c) Was sich ändern müsste.** Grenze je Modell aus der geladenen Konfiguration lesen (SAO 64, SA3 256 abzüglich Präfix, AudioLDM2 128), mit dem Tokenizer des jeweiligen Modells zählen (t5gemma ≠ T5), und den Text der Seite korrigieren.

---

## 6. Die LRO-Kombination übergeht die bekannte Grenze des Kontextfensters und kollidiert mit dem geplanten Dialog

**(a) Was falsch ist.** „Was im Code dafür fehlt“ nennt das Zurückschreiben der Reglerstellungen, `revise` und die Herkunft. Es fehlt der Punkt, den der zitierte Plan selbst als Vorbedingung markiert: das Kontextfenster. Außerdem nutzt die Seite dasselbe Prompt-Feld und denselben GENERATE-Druck für die Kombination, für die der Plan schon eine andere Bedeutung festlegt.

**(b) Belege.**
- `docs/plans/PLAN_lro_dialog.md` §4 (Zeilen 142–158): Systemprompt 35.118–35.186 Tokens, eine frische Erzeugung schickt bereits 60.300–61.518 Tokens in den Schreibzug, einer von vier Läufen lief über (Tabelle Zeilen 124–128, „Requested tokens (69856) exceed context window of 65536“), und ein Dialogschritt mit **einem** Körper landet bei rund 67k: „**the dialogue cannot run reliably in the current window.** This has to be solved first“. Das Fenster ist unverändert `_GGUF_N_CTX = … 65536` (`pipe_inference.py:931`). Die Kombination schickt bis zu drei platzierte Instrumente: eigene Körper (1.957–2.233 Tokens je Körper laut §4) und zusätzlich geöffnete Bibliotheksseiten. Sie liegt damit über dem, was der Plan schon als nicht tragfähig misst.
- Routing laut Plan (Zeilen 22–26): „With an orchestra running and Re-Prompt Off, GENERATE hands the author the running body together with the field text.“ Die Seite legt auf dieselbe Taste und dasselbe Feld „mit belegten Plätzen käme ein Block dazu“. Liegt CURRENT auf einem Platz, überlagern sich die beiden Bedeutungen. Die Seite klärt das nicht.
- Der Plan hat das automatische Öffnen der Einträge eines Körpers ausdrücklich zurückgenommen, „it keeps Python out of the choice“ (Zeilen 78–81). Die Seite öffnet die Seiten platzierter Bibliothekseinträge automatisch. Weil der Spieler sie platziert, mag das vertretbar sein, aber die Seite nennt den Widerspruch zur Entscheidung nicht.
- Eigene Instrumente tragen mehr als den Körper: `CsoundCacheEntry::settings` („what the author asked of the synth itself“, `src/PluginProcessor.h:308`), also die SET-Zeilen für Filter, Hüllkurven, LFOs und Effekte (`backend/lco_write.py`, `_PARAMS_HEAD`, Zeilen 634–690). Die Tabelle „Wo Instrumente heute liegen“ nennt sie nicht, und die Nachricht an das LLM würde sie verlieren.

**(c) Was sich ändern müsste.** Das Kontextfenster als erste Vorbedingung nennen und mit einer Zahl belegen (Tokens für 1, 2, 3 platzierte Körper). Die Bedeutung von GENERATE gegen das Routing in PLAN_lro_dialog festlegen. Sagen, was mit den SET-Einstellungen eines platzierten eigenen Instruments geschieht.

---

## 7. Das Drift-Band an der A/B-Strecke ist ein fester Bereich und zeigt rund ein Drittel der echten Auslenkung

**(a) Was falsch ist.** Das Band soll „den Bereich“ der Drift zeigen. Gezeichnet ist ein fest eingetragenes Intervall, das nicht aus dem dargestellten Amt 35 % folgt.

**(b) Belege.** `fs_panels.py:186`: `thumb, ghost, lo = npos(0.35), npos(0.62), npos(0.10)`, das Band reicht von `lo` bis `ghost`. Echt gilt: Versatz = Welle · Tiefe · halfRange mit halfRange 2,0 für A/B (`src/dsp/DriftLFO.cpp:43`, `DriftLFO.h:9–12`) und Tiefe 0..1 (`PluginProcessor.cpp:2389–2391`). Bei 35 % sind das ±0,70, also α von −0,35 bis 1,05. Auf der Kurve des Reglers liegt das bei 29,1 % bis 86,2 % des Wegs, das sind 57 % der Strecke, bei 1200 rund 535 px. Gezeichnet sind 61,2 % bis 77,8 %, also 17 % der Strecke, rund 155 px. Den Ring bei 0,62 erreicht die Sinuswelle, der Scheitel liegt bei 1,05.

**(c) Was sich ändern müsste.** Das Band aus Amt, Wellenform und halfRange rechnen. Für die Modi Step-in/Combo (Faktor 0,25, `PromptPanel.cpp:5336`) und Layer (Verschiebung des Fensters) eigene Darstellungen vorsehen.

---

## 8. „Drei Plätze, weil der Host drei Teile mischt (kvol1–kvol3) und drei Reglerspalten hält“ vermengt zwei Grenzen, die der Code ausdrücklich trennt

**(a) Was falsch ist.** Die drei Plätze werden aus einer einzigen „Drei“ abgeleitet, und die Zeichnung setzt „Level N“ über die Spalte N. Der Code hat zwei unabhängige Grenzen: drei Mischschichten (`kvol1..3`) und höchstens drei Spalten zu vier Reglern, je eine Spalte pro **Bibliothekseintrag**.

**(b) Belege.** `src/dsp/LroControls.h:58–69`: „NOT the parts above, and never to be counted with the same number … two layers built from one entry are one column“. `backend/lco_write.py:1047–1061`: „Answering ‚how many columns‘ with ‚how many parts‘ put a level under a column heading that drove a variable the body never read“. Ein eigenes Instrument „a > b“ aus einem einzigen Eintrag belegt zwei Schichten und eine Spalte. Zwei Einträge in einer Schicht belegen eine Schicht und zwei Spalten. Wie viel auf drei Plätze passt, hängt also davon ab, was die Instrumente enthalten, nicht von der Zahl der Plätze. Die Paarung „Level N über Spalte N“ hat auch das heutige Panel (`SynthPanel.h:195–200`). Die Zeichnung erbt sie, die Seite leitet aber zusätzlich ihre Platzgrenze daraus ab.

**(c) Was sich ändern müsste.** Beide Grenzen getrennt nennen und die Plätze nicht als „Teile“ begründen. Sagen, was passiert, wenn die Summe der Schichten (fest drei, `lco_write.py:816–820`) oder der Spalten überschritten wird. Heute verwirft der Host Spalten über drei stillschweigend (`LroControls::refused`, nicht angezeigt). Für Schichten über drei gibt es im Gerüst keine Variable.

---

## 9. Beschriftungen: Die Seite behauptet, BJ habe über die Stationsnamen nicht entschieden. Seine Regel gilt für alle Beschriftungen.

**(a) Was falsch ist.** Die Seite schreibt: „Ob ihre Stationsnamen unter Ihre Regel für Beschriftungen fallen, haben Sie nicht entschieden; ich habe sie gelassen.“ Gelassen sind „HEARD“, „OPENED“, „RUNNING“ und vor allem „WROTE“ mit dem Modellnamen darunter, dazu „4 of 115 entries opened“. Neu eingeführt sind „OWN“ und „CURRENT“, beides Adjektive, keine Nominalphrasen.

**(b) Belege.** Projektgedächtnis `feedback_labels_name_a_thing.md`, BJ am 18.12.2026 wörtlich: „Label beschreiben keinen fiktionalen handlungsagent. Du schreibst nicht, kein LLM schreibt … ALLE FUCKINBG LABEL ZEIGEN EINE SACHE AN.“ Unter „Geltung laut BJ“ steht dort: ALLE Label. „WROTE / gemma-4-12b“ ist genau die Form „das Modell schrieb“, die er verworfen hat. Die Zeichnungen: `fs_shots/lro1200.png`, rechte Karte, und INSTRUMENTS links („OWN“, „CURRENT“).

**(c) Was sich ändern müsste.** Stationsnamen als Sachen benennen (etwa PROMPT, LIBRARY ENTRIES, CSOUND CODE / MODEL, COMPILE STATE). „OWN“ und „CURRENT“ durch Nominalphrasen ersetzen. Den Satz, BJ habe nicht entschieden, streichen.

---

## 10. Die Prüfung `check3.py` misst nur das, was die Zeichnung ohnehin richtig macht

**(a) Was falsch ist.** Die Tabelle in Abschnitt 8 („passt: … 0 laufen über … 0 abgeschnitten“) liest sich als Nachweis der Benutzbarkeit. Das Werkzeug prüft aber nur Textkästen mit der Klasse `t`, an einem einzigen Inhaltszustand je Panel und an drei Fenstergrößen.

**(b) Belege.**
- Impulstext und Prompttext (`.itx`) haben keine Klasse `t` und werden nie gemessen (`check3.py`, Schleife `mk.querySelectorAll('.t')`). Bei 1200 ist das Impulsfeld rund 497 × 75 px groß, mit fs·1,35 ≈ 15 px Schrift und 1,25 Zeilenhöhe. Sichtbar sind damit rund zwei Zeilen, rund 130 Zeichen, grob 30 Tokens, neben einem Zähler bis 256. Weil `.imp` `overflow:hidden` hat, schneidet ein längerer Impuls ab, ohne dass das Werkzeug es meldet. Getestet ist nur „rain on a tin roof“.
- Überlappung wird nur zwischen Text und Text geprüft. Text gegen Daumen, Ring, Band, Kreise oder Linien der Karte prüft das Werkzeug nicht. SVG-Text wird nur darauf geprüft, ob er die SVG verlässt.
- Klickziele werden nicht gemessen: Dim-Balken bei 1200 rund 1,5 px breit (die Seite nennt das, das Werkzeug nicht). Die Zellen des Schichtenbilds sind bei 1200 rund 2 px hoch, 20 Zeilen auf rund 58 px (`fs_shots/t51200.png`, Spalte x = 1104, y 119–177). Die Bandkanten sind dort kaum lesbar.
- Nur ein Zustand je Panel ist geprüft: zwei von drei Plätzen, sieben Einträge unter OWN (`.owns{overflow:hidden}`; real bis zu CURRENT + 4 SNAP + 16 CACHE + Presets), zwei von drei Reglerspalten, nur Sampler, nur Linear und Layer, kurze Prompts. Die Seite sagt „die Liste rollt“, das Werkzeug kann das nicht prüfen.
- Das Fenster lässt sich stufenlos zwischen 1200 und 2400 ziehen, das Layout ist aber nur für 1200, 1300 und 2400 definiert (siehe 11).

**(c) Was sich ändern müsste.** Textkästen ohne `t` einbeziehen und mit langen und maximalen Inhalten prüfen (256-Token-Impuls, drei volle Spalten, 21+ OWN-Einträge, alle ENGINE-Zustände). Text gegen Grafik auf Überlappung prüfen, Klickziele messen, Zwischengrößen prüfen. Die Tabelle als „Text läuft nicht über“ beschriften, nicht als „passt“.

---

## 11. „Jedes Maß darin ist ein Anteil der Fläche“ stimmt nicht, und die Zeichnung bei 2400 ist das kleine Layout vergrößert

**(a) Was falsch ist.** Schriftgröße und Kopfzeilenhöhe sind feste Tabellenwerte für drei Fenstergrößen. Für jede Größe dazwischen gibt es keine Regel. Bei 2400 bleiben dieselben Anteile stehen, die zusätzliche Fläche wird zu Leerraum, während die beiden Felder, die Fläche brauchen, unter dem heutigen Stand bleiben (siehe 3).

**(b) Belege.** `fs_panels.py:13–20`: `FS = {1200: …fs=11.0, hd=17 …, 1300: …fs=11.5, hd=19 …, 2400: …fs=13.0, hd=20}`. Daneben stehen feste Pixelmaße im CSS (`.axline` 4 px, `.vol i` 16 px, `.sq.dice i` 3 px). Bei vierfacher Fläche (2400 × 1580 gegenüber 1200 × 780) wächst die Schrift nur um den Faktor 1,18. `fs_shots/t52400.png`: Impulsfelder rund 990 × 155 px für eine Zeile Text. `fs_shots/lro2400.png`: Prompt-Feld rund 870 × 600 px leer, das untere Drittel von PROMPT ORCHESTRA leer, die Stationen der Karte über 900 px verteilt.

**(c) Was sich ändern müsste.** Schrift und Kopfhöhe als Funktion der Fenstergröße festlegen (oder den Satz streichen). Für große Fenster die Zusatzfläche den Arbeitsflächen geben: Dim Explorer, Wellenform, Schichtenbild.

---

## 12. Die Zustandsbeschreibung der Spalte, mit der der Bedarf begründet wird, ist falsch

**(a) Was falsch ist.** „Die 768 Balken des Dim Explorer teilen sich rund 290 Pixel.“ In der Spalte zeichnet der Dim Explorer keine 768 Balken.

**(b) Belege.** `DimensionExplorer.cpp:424–428` und `546–560`: Die Mini-Ansicht ist ein gebündeltes Spektrum mit `numBins = juce::jlimit(8, 28, …)`. Die 768 Einzelbalken gibt es nur in der Überlagerung, rund 1068 px breit bei 1200.

**(c) Was sich ändern müsste.** Den Satz korrigieren und den heutigen Stand richtig gegenüberstellen: Mini-Spektrum in der Spalte, Editor in der Überlagerung.

---

## 13. Abschnitt 4 begründet die Systematik mit einer falschen Eigenschaft der LFOs, und die Zielliste ist stillschweigend gekürzt

**(a) Was falsch ist.** „Wie die LFOs sind die Regler für alle Stimmen gleich und ändern sich höchstens pro Block.“ LFOs können pro Stimme laufen und liefern Werte pro Sample. In der „Liste der LFOs“ fehlt außerdem Scan.

**(b) Belege.** `src/dsp/SynthVoice.h:273–281`: `perVoiceLfo1..3 // used when LFO mode == Trigger`, dazu Puffer pro Stimme. Im Free-Modus gibt es einen globalen Puffer. `BlockParams.h:703–747`: LfoTarget umfasst Filter, **Scan**, Pitch, Dly Time/FB/Mix, Rev Mix, Noise Lvl, ENV1–5 Amt und Drift1–3 Amt.

**(c) Was sich ändern müsste.** Die Grenze (global, Blocktakt) als Eigenschaft der LRO-Regler begründen, nicht über die LFOs. Scan aufnehmen oder sagen, warum es fehlt (es wirkt im LRO-Modus nicht).

---

## 14. LRO als eigenes Plugin: Die Liste dessen, was „dazukommt“, ist unvollständig

**(a) Was falsch ist.** Die Seite nennt Stimmenzahl, Stimmung, Oktave, Lautstärke-Hüllkurve und Gesamtlautstärke. Die Anleitung an das LLM beschreibt dem Autor aber das ganze Instrument um den Oszillator, und er schreibt SET-Zeilen dafür. Der Knopf KNOBS, der in der Plugin-Zeichnung steht, hätte dort keine Ziele.

**(b) Belege.** `backend/lco_write.py`, `_PARAMS_HEAD` (Zeilen 634–690): „a filter, five envelopes, three LFOs, three slow drift LFOs, aftertouch amounts, noise, an amplifier chain … and two effects“ sowie „a switch called KNOBS puts them on the player's patch“. Gebaut wird das über `system_prompt(params=synth_params)` (Zeile 4524). `fs_shots/lroplugin1200.png` zeigt KNOBS. Außerdem fehlen im Plugin-Fenster die Einstellungen für Modellinstallation und API-Anbieter (heute im Settings-Overlay, PromptPanel-Tooltip „Install the language model in the Models settings tab“) und das Rauschen der ENGINE-Kopfzeile.

**(c) Was sich ändern müsste.** Sagen, dass Systemprompt und SET-Mechanismus für das Plugin angepasst werden müssen oder Filter, Hüllkurven, LFOs und Effekte mitkommen. Settings und Rauschen in die Liste aufnehmen.

---

## 15. Kleinere Fehlangaben

- **„47 Einträge“**: `lco_library.json` hat 47 Instrumente, 51 Adjektive und 17 Bewegungen, zusammen 115 Einträge. Die eigene Zeichnung zeigt „4 of 115 entries opened“. Das Regal LIBRARY beschränkt „die vorhandenen Instrumente“ auf die sechs abgenommenen (Feld `curated`). Dass die übrigen 41 Instrumente nicht platzierbar sind, steht nicht da.
- **„Polnamen … Daten da“**: Die Polbeschriftungen gibt es im Code, sie sind bewusst ausgeblendet (`AxesPanel.cpp:305`: „Pole labels no longer shown (axis name visible in dropdown text)“, `AxesPanel.h:79–80`). Die richtige Einordnung ist „vorhanden, abgeschaltet“, nicht „Daten da“.
- **Modellname im LRO-Kopf**: Der echte Reiter zeigt „Gemma 4 12B“ oder den vollen Ordnernamen `gemma-4-12b-it-qat-q4_0`, ohne Modell „no language model“ (`PromptPanel.cpp:4219–4246`). „gemma-4-12b“ ist keines davon.
- **Sequencer**: Es fehlen die Knöpfe zum Speichern und Laden des Patterns (`SequencerPanel.h:100–101`, im Render `ui2/t5seq.png` rechts neben „Octave Bounce“) und die MIDI-LED (`SequencerPanel.h:79–80`, der Punkt nach Shuffle).

---

## Geprüft und nichts gefunden

- A/B-Kurve: A und B bei 14,6 % und 85,4 % des Wegs (`PluginProcessor.cpp:2114–2131`, `sign(c)·c²` mit A = −1, B = +1, siehe Kommentar `PromptPanel.cpp:3843–3850`). Bereich −2..+2. Regler in der Grundgröße rund 110 px mit den Marken A, 0, B.
- Sechs Modusknöpfe. Layer heute schon als Regler mit zwei Griffen (`PromptPanel.cpp:3777–3793`). Combo 1 und 2 mit den Bändern 0–4 und 5–14 bei 20 Blöcken. Linear überall dieselbe Mischung.
- SA3 Small: 8 Schritte (`PromptPanel.cpp:2226–2234`), 20 Blöcke (`model_config.json`, depth 20). SA3 256 Tokens.
- `GenerationResult` enthält `embeddingA`, `embeddingB` und `embeddingBaseline`. `AnalyzeResult` liefert Tags und Spektralwörter, angezeigt werden sie in der T5-Spalte nicht.
- `getLastSeed`. VAR mit none/last/auto. Würfelkategorien im Rechtsklick-Menü. Die Namen der Re-Prompt-Haltungen nur in den Tooltips. Kopplung B only / AB add / AB replace.
- Statuszeile 20 px hoch. Der Schleier der Dim-Überlagerung deckt das ganze Fenster (`MainPanel.cpp:4518, 4805`). Balkenbreite 1,5 px bzw. 3 px.
- LRO: sechs abgenommene Instrumente, im Synth genannt (`curated`, `SynthPanel.cpp:3400–3441`). Die Nachricht an das LLM ist der Prompt (`lco_write.py:4487–4501`; `previous`/`correction` werden nicht gesendet). `revise` steht im Backend nicht. „a + b“, „a through b“ und „a > b“ stehen in `_SYSTEM_HEAD` (Zeilen 534, 548, 549). `MainPanel` ist DragAndDropContainer. `LroControls::refused` wird nicht angezeigt. `Knob::value` ist die Startstellung. Der Cache hat 0/2/4/8/16 Einträge. Presets erscheinen als „LRO“. Ein Körper enthält keine Lautstärke-Hüllkurve (`_SYSTEM_HEAD`, „Do NOT write an amplitude envelope“).
- Die zwölf Regler `lro_p1a…p3d` werden einmal pro Block gelesen und gehen für alle Stimmen gleich an die Engine (`PluginProcessor.cpp:5915–5929`). Keine Quelle moduliert sie. `ModulationMatrix` ist ein Stub, eine gemeinsame Matrix gibt es also tatsächlich nicht.
- Sequencer: 32 Schritte bei 1300 rund 26 px pro Spalte, „Bind“ abgeschnitten („Bi“ in `ui2/t5seq.png`). Gen-Monitor rund 160 px breit.
- Flächenangaben in Abschnitt 1 (Spaltenbreiten 300/325/≈420, 1200 × 780 gegenüber 864 × 524 ≈ Faktor 2,07). Kontrast der Zeichnungsfarben #8b90a8 und #c9cfee gegen die Hintergründe zwischen 4,1:1 und 11,6:1.
