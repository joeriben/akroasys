Modell: claude-opus-5-5; Effort: in meiner Umgebung als „reasoning_effort 40“ angegeben. Ob das der Stufe „xhigh“ entspricht, die BJ verlangt hat, kann ich nicht feststellen.

# Gegenprüfung 1: Fullscreen-Panel (dritte Fassung der Vorschlagsseite)

Geprüft wurden: der Text der Seite (`/private/tmp/claude-502/s/628718764831/scratchpad/page3/page_text.txt`, im Folgenden „Seite Z. n“), die Zeichnungen in `.../scratchpad/fs_shots/` und `.../scratchpad/page3/`, ihre Quelle `.../scratchpad/fs_panels.py`, die unveränderten Editor-Renderings, das Handbuch und der Code im Repo. BJs Wortlaut stammt aus `memory/ACTIVE_WORKORDERS.md` ab Z. 1120 und aus den Regeldateien.

Befunde, der schwerste zuerst.

---

## 1. Das LRO-Plugin widerspricht dem, was der LRO-Autor heute schreibt, und zwei Entscheidungen BJs

(a) Die Seite sagt: „Das Fullscreen-Panel des LRO ist bereits ein vollständiges Fenster. Für ein eigenes Plugin kommt dazu, was das Panel im Synth voraussetzt: Stimmenzahl, Stimmung und Oktave im Kopf, eine Lautstärke-Hüllkurve und die Gesamtlautstärke“ (Seite Z. 251–253). Das stimmt nicht. Der Klang des LRO besteht heute aus dem Csound-Körper UND den Einstellungen, die der Autor für Filter, fünf Hüllkurven, drei LFOs, drei Drifts, Aftertouch, Noise, Verstärkerkette, Delay und Reverb schreibt. Der KNOBS-Schalter setzt sie auf den Patch. Das Plugin auf der Zeichnung hat keines dieser Module, zeigt aber den KNOBS-Knopf weiter an. Die Seite verkleinert die Frage auf die Modulationsziele („bleiben der Modulationsquelle … nur Pitch und der Betrag der Hüllkurve“, Z. 257) und gibt sie als „die erste Frage der Auskopplung“ (Z. 258) an BJ zurück.

(b) Belege:
- `backend/lco_write.py:634–647`: „Your oscillator sits inside a real instrument: a filter, five envelopes, three LFOs, three slow drift LFOs, aftertouch amounts, noise, an amplifier chain … and two effects (delay, reverb). For this sound you may set them. … a switch called KNOBS puts them on the player's patch“.
- `src/PluginProcessor.cpp:11505–11546`, BJ 2026-07-29 im Kommentar: „the author steers the filter (and the envelopes and LFOs) from OUTSIDE — through the synth's own parameters — not with a `tone` baked into the Csound body.“
- `src/gui/PromptPanel.cpp:2835–2842`, BJ 2026-08-01: „Ist der Button deaktiviert, kann dennoch eine virtuelle Einstellung vorgenommen werden. Sie wird halt nur erst aktiv wenn user knobs aktiviert“. Begründung dort: Wurde dem Autor diese Liste vorenthalten, schrieb er „a different, smaller instrument — one with no filter and no envelopes“.
- Zeichnung `fs_shots/lroplugin1200.png`: rechts unten KNOBS; unten nur ENVELOPE und Vol; `fs_panels.py:395–404`.

(c) Der Abschnitt zum Plugin muss von dem ausgehen, was ein LRO-Klang tatsächlich ist: Körper plus die Synth-Einstellungen, die der Autor schreibt. Dann zwei Möglichkeiten zeigen: Das Plugin bringt diese Module mit, oder es spielt ein anderes, kleineres Instrument als das, was der Autor geschrieben hat. Die Sätze „bereits ein vollständiges Fenster“ und der Satz, der die Frage an BJ zurückgibt, müssen gestrichen werden.

## 2. Das Ordnungsprinzip der T5-Ansicht ist falsch, und die Zeichnung folgt ihm auch nicht

(a) „Das Panel ordnet den ganzen Oszillator von oben nach unten in der Reihenfolge, in der das Backend rechnet: Impulse, A/B und Injektion, Achsen, einzelne Dimensionen, Magnitude und Chaos, Erzeugen, das Fragment“ (Seite Z. 41–42). Das Backend rechnet in einer anderen Reihenfolge: Mischung A/B → Magnitude → Chaos (Rauschen) → Achsen → einzelne Dimensionen. Magnitude und Chaos kommen also VOR den Achsen. Die Zeichnung legt außerdem das Fragment (ENGINE mit Wellenform) ÜBER die Zeile mit DURATION/MAGNITUDE/CHAOS/GENERATE, also gegen die Reihenfolge, die der Text selbst behauptet. Die einzige ordnende Idee, die die T5-Ansicht zum Verstehen anbietet, stimmt weder mit dem Code noch mit der eigenen Zeichnung überein. Für diesen Teil hat BJ die vorige Fassung „Schwachsinn“ genannt.

(b) `backend/pipe_inference.py:3153–3179`: `apply_pre_offsets` = „Magnitude + noise + semantic axes“ in dieser Folge, danach `apply_dim_offsets`. Zeichnung `fs_shots/t51300.png`: Zeile ENGINE bei y≈585–680, darunter DURATION/MAGNITUDE/CHAOS und GENERATE bei y≈690–835; `fs_panels.py:297–332`.

(c) Entweder die Anordnung folgt wirklich der Rechenfolge (Mischung → Magnitude/Chaos → Achsen → Dimensionen → Erzeugen → Fragment), oder der Satz wird gestrichen. Ein Satz über den Code, den man nicht nachgesehen hat, darf nicht stehen bleiben.

## 3. Das Bild „steps × layers“ und das Modus-Bild zeigen falsch, wann und was Impuls B einspeist

(a) Das Bild soll zeigen, „in welchen Schritten und Schichten Impuls B anliegt“ (Seite Z. 77). Die Bildunterschrift sagt: „jeweils ab dem Übergangsschritt (Vorgabe 0,6 der Schritte)“ (Z. 108–109). Der Wert 0,6 ist nur die Ausweichzahl im Backend. Das Plugin schickt immer `transition_at = 0,5 − 0,45 · Regler`. Bei der gezeichneten Reglerstellung 0,60 beginnt die späte Phase deshalb bei 0,23, also ab Schritt 2 von 8 (sechs Schritte). Gezeichnet ist ein Beginn ab Schritt 5 (drei Schritte). In der späten Phase liegt auch nicht reines B an, sondern `_blend_ab(A, B, 0,6)`, das ist ungefähr 0,2·A + 0,8·B. Gezeichnet ist reines B (gelb). Das betrifft Step-in und Combo 1–3, also vier der sechs Bilder. Bei Layer ist die Bandkante im Code eine Sigmoid-Rampe, gezeichnet ist eine harte Kante. Dazu beruft sich die Seite auf BJ: „Eine Anzeige, kein Regler … wie Sie es für die Injektion festgelegt haben“ (Z. 77). Seine Festlegung begründet die Grenze aber gerade mit dem Anblick: „A full matrix of layer × step × strength × mode … would push T5ynth toward an opaque technical lab panel“. Das neue Bild ist ein Gitter aus 8 × 20 Zellen, Schritte gegen Schichten, und steht dauerhaft neben dem A/B-Regler. Im Modus Linear zeigt es eine gleichfarbige Fläche.

(b) `src/gui/PromptPanel.cpp:3881–3890` (Zuordnung `injectionTransitionAt`, `latePhaseAlpha = t`); `src/inference/PipeInference.cpp:1098–1099` (beides wird immer gesendet); `backend/pipe_inference.py:2935–2944` (0,6 nur als `request.get`-Vorgabe), `3219–3220` und `3257–3258` (späte Phase = `_blend_ab(…, late_phase_alpha)`), `3343–3345` (Sigmoid bei Layer); Handbuch `resources/akroasys_Guide.html:886`: „1 = early transition + pure B in the late phase“. Zeichner: `fs_panels.py:71–95` (`trans=0.6`, späte Zellen = `'b'` = reines B). Bild `page3/modes.png`, Felder 2, 4, 5, 6. BJs Grenze: `memory/feedback_injection_ui.md`.

(c) Wird das Bild behalten, dann aus der echten Zuordnung des Plugins gezeichnet (Beginn aus dem Regler, Mischanteil als Farbabstufung), und der Satz „wie Sie es … festgelegt haben“ fällt weg. Dass ein dauerhaftes Gitter aus Schichten und Schritten neben dem Regler unter BJs Grenze fällt, ist auf der Seite offen als Frage an ihn zu stellen und darf nicht als erfüllt behauptet werden.

## 4. Die Karte POSITION, der Kern der T5-Ansicht, zeigt einen Punkt, den es so nicht gibt, und lässt weg, wofür der Oszillator da ist

(a)
- Die Karte sieht in allen Modi gleich aus. Im Modus Layer (Zeichnung g4) gibt es kein α. Trotzdem zeigt die Karte einen Punkt bei α = 0,35 zwischen A und B, einen Drift-Ring sowie „Drive 0.93 / cos A 0.58 / cos B 0.81“.
- Die Daten, auf die die Seite verweist („A, B und der fertige Vektor kommen heute nach jeder Erzeugung gemittelt zurück“, Seite Z. 83), tragen die Karte nicht. `embeddingBaseline` ist der Vektor VOR den Eingriffen des Dim Explorer. In Step-in, Layer und Combo ist er der bearbeitete Vektor von A allein. `embeddingB` ist null, wenn B leer ist. Bei nur einem ausgefüllten Feld setzt das Plugin im Modus Linear α fest auf ±1, gleich wo der Regler steht. In diesen Fällen zeigt die Karte etwas anderes als das, was gerendert wird.
- Drive gibt es im Backend nicht; die Zahlen sind erfunden (die Seite sagt das). cos A und cos B aus gemittelten Vektoren vor der Projektion sind etwas anderes als die Richtung in BJs Messung, nämlich über die echten Tokens nach `to_cond_embed`. Die Seite stellt beides aber unter „Ihre Messung“ nebeneinander.
- Zum Zweck: Die Seite fasst das Handbuch so zusammen: „zwei Impulse werden zu zwei Punkten im Raum des Modells, und jeder Regler bewegt den Punkt, der dann gerendert wird“ (Z. 36–37). Der Satz im Handbuch geht weiter: „… between them, and well past both, into regions no phrase can name“. Und weiter: „Most of the travel those controls allow leads out of the region any text can address.“ Die Karte stellt genau die Ebene dar, die die beiden Texte aufspannen. Alles, was diese Ebene verlässt (Achsen, Chaos, Dimensionen), steckt in der einen Zahl „Off-plane“. Magnitude bis 5,0 lässt sich gar nicht zeichnen, weil der Kreis einen festen Radius hat und `map_svg` die Magnitude gar nicht als Eingabe bekommt. Damit zeigt die neue Erklär-Anzeige vor allem den textnahen Teil und verdichtet den Teil, für den der Oszillator laut BJ existiert, auf eine Zahl.
- Beschriftung: „0“ bezeichnet auf der Strecke die Mitte zwischen A und B, auf der Karte den Nullpunkt (unbedingt). Beide Bedeutungen stehen in zwei Feldern nebeneinander. „Off-plane“ und „cos A“ sind Fachjargon bzw. eine eigene Prägung. BJs Regel: „labels must be immediately understandable, not cryptic or clever“.
- Die eigene Notiz des Autors vom 18.12. führt genau diese Anzeige als „Drive/Richtung-Anzeige (neue Anzeige, braucht eigenen Auftrag)“. Jetzt ist sie das Mittelstück der T5-Ansicht.

(b) `fs_panels.py:139–177` (`map_svg(mw, mh, fs)`, ohne Modus und ohne Magnitude), `fs_panels.py:281` (wird ohne Modus aufgerufen); Bild `fs_shots/t5layer1300.png`, Feld POSITION. `src/inference/PipeInference.h:165–167` („final conditioning before DimensionExplorer offsets“, „zeros if no B“); `backend/pipe_inference.py:3225, 3250, 3272` (`baseline_pooled` = A); `src/gui/PromptPanel.cpp:3878–3880` (α fest bei einem Prompt). Handbuch `resources/akroasys_Guide.html:224` und `:781`. CLAUDE.md, Abschnitt „The T5 Oscillator's Existence Purpose“ (Drive und Richtung „over the real tokens“, „same projected tensor“). `memory/feedback_synth_ui_english_only.md`. `memory/ACTIVE_WORKORDERS.md:1135`.

(c) Wenn eine Karte bleibt, dann so, dass das Verlassen der Textebene ihr Hauptinhalt ist und nicht ein Restwert. Sie braucht ein Verhalten je Modus (oder sie fehlt in den Modi ohne α), und der Fall mit einem Prompt (Spiegel durch den Nullpunkt) muss darstellbar sein. Die Seite muss sagen, welche dieser Größen heute fehlen und erst gebaut werden müssten. Die Zusammenfassung des Handbuchs ist vollständig zu zitieren. Beschriftungen ohne Jargon, und ein „0“ nur für eine Sache.

## 5. Stationsnamen HEARD / OPENED / WROTE / RUNNING: eine entschiedene Regel wird als offen zurückgegeben

(a) Die Seite: „Ob ihre Stationsnamen unter Ihre Regel für Beschriftungen fallen, haben Sie nicht entschieden; ich habe sie gelassen“ (Seite Z. 144). Zwei Absätze vorher behauptet sie: „Beschriftungen nennen in allen Zeichnungen eine Sache“ (Z. 103). BJ hat entschieden, und zwar für ALLE Label; „WROTE“ ist wörtlich das Verb, das er verboten hat. „HEARD“ und „RUNNING“ sind ebenfalls Handlungen, keine Sachen. „OWN“ (Kopf des Regals) ist ein Adjektiv.

(b) BJ 2026-12-18: „Label beschreiben keinen fiktionalen handlungsagent. Du schreibst nicht, kein LLM schreibt, Ihr sagt lediglich Token hervor. ALLE FUCKINBG LABEL ZEIGEN EINE SACHE AN.“ (`ACTIVE_WORKORDERS.md:1153`, `memory/feedback_labels_name_a_thing.md`). Zeichnungen `fs_shots/lro1200.png`, `lro1300.png`, `lroplugin1200.png`, rechte Spalte; `fs_panels.py:375–378`, `:420`. Regel `memory/feedback_requirement_is_not_a_decision.md` (Index: „Lücke in einer erteilten Vorgabe = Defekt; … nie ‚Deine Entscheidung‘“).

(c) In den Zeichnungen die Stationen mit Sachnamen beschriften, und zwar mit dem, was dort zu sehen ist (eine Lesart, geöffnete Einträge, ein Modellname, ein Kompilierstatus). Z. 144 streichen, Z. 103 erst dann stehen lassen, wenn sie stimmt.

## 6. Die Legende der T5-Tabelle verdeckt, was nicht bestellt ist, und die Zeichnungen markieren nichts

(a) Die Legende hat vier Klassen. Nur „neu, von mir“ trägt den Zusatz „steht nicht in Ihrem Auftrag“ (Seite Z. 52–55). Unter „Daten da“ und „Synth-Feld“ stehen neue sichtbare Elemente, die BJ ebenso wenig angeordnet hat: das Kategorie-Feld, die Polnamen, die Seed-Zahl, die Zeile TAGS (Ausgabe des Hörmodells), dazu DRIFT, REGENERATE und ENGINE in der Oszillator-Ansicht. Als „vorhanden“ läuft eine Umgestaltung: Die RE-PROMPT-Haltungen werden von sieben Zeichen zu sieben Wortknöpfen (Z. 97). Die T5-Tabelle hat, anders als die LRO-Tabelle, keine Spalte mit BJs Satz. In den Zeichnungen selbst ist kein eigenes Element vom Vorhandenen zu unterscheiden. BJ urteilt nach Bildern; sein „NIRGENDWO AUTORISIERT“ fiel auf ein Bildschirmfoto.

(b) Seite Z. 52–101. `memory/feedback_stop_loss_fable_overconfidence.md`: „vor jedem sichtbaren Element steht BJs Satz, der es anordnet“; die Notiz des Autors dazu: „Was von mir kommt, ist als meins markiert oder bleibt weg“ (`ACTIVE_WORKORDERS.md:1187`). CLAUDE.md: „Never add UI elements not requested.“ Bild `fs_shots/t51300.png`: Tokenzähler, Marken −2/+2, Driftband, Gitter, POSITION, Seed und TAGS sehen aus wie vorhandene Bedienelemente.

(c) In der Tabelle zwei Klassen: „von Ihnen angeordnet (Satz)“ und „nicht angeordnet“. Alles andere fällt unter die zweite. In jeder Zeichnung die nicht angeordneten Elemente sichtbar kennzeichnen, z. B. durch einen Rahmen oder eine Ziffer, die auf die Tabelle verweist.

## 7. Der schwierige Teil des bestellten LRO-Inhalts bleibt ungeprüft

(a) BJ: „Ich habe gesagt User können IHRE FUCKIGN EIGENEN INSTRUMENTE KOMBINIEREN. DAVON IST NATÜRLICH NICHTS ZU SEHEN WEIL DAS SCHWIERIG IST.“ Bestellt waren „geprüfte Layout-Vorschläge“. Die Seite zeichnet Regal und Plätze und sagt dann selbst: „Ein Weg, dem LLM einen vorhandenen Körper mitzugeben, ist geplant, aber nicht gebaut“ (Z. 197). Und: „Nicht geprüft: ob bei einem mitgegebenen eigenen Körper die Reglerzeilen im Ergebnis erhalten bleiben. Das zeigt erst ein echter Lauf“ (Z. 202–203). Geprüft (§8, Z. 284–295) sind Überläufe von Beschriftungen in 18 Feldern („passt“). Ob die Kombination eigener Instrumente überhaupt trägt, ist nicht geprüft. Ein Lauf des Backends mit einem eingesetzten Körper und dem gezeigten Block hätte sich ohne Eingriff in den Synth machen lassen.

(b) `ACTIVE_WORKORDERS.md:1169` und `:1121`; Seite Z. 187–203, 284–295.

(c) Vor einer neuen Vorlage einen echten Lauf mit dem Block aus Z. 171–176 (ein Bibliothekseintrag plus ein eigener Körper samt Reglerstellungen, „parallel“ und „seriell“) und das Ergebnis auf der Seite zeigen: Hat das Ergebnis die Reglerzeilen beider Teile, und hält es die Grenze von drei Teilen ein? Ohne diesen Lauf ist der Vorschlag in dem Punkt, den BJ benannt hat, ungeprüft.

## 8. Drei Plätze und das Aufschlagen erzwungener Seiten: zwei Beschränkungen, die der Text selbst nicht trägt

(a) Für die drei Plätze heißt es: „Drei, weil der Host drei Teile mischt (kvol1–kvol3)“ (Z. 138). Wenige Zeilen später: „Die Grenze von drei Teilen … gilt für das Ergebnis. Ein eigenes Instrument, das selbst aus zwei Teilen besteht, bringt beide mit“ (Z. 193–194). Die Grenze betrifft also das Ergebnis, nicht das Material, das man dem Autor gibt. Eine Kette „a through b“ oder „a > b“ aus vier Instrumenten kann der Autor in weniger Teile fassen. Die Obergrenze der Plätze begrenzt ohne Grund, was der Spieler übergeben kann. BJs USP ist die freie Kombination.
Außerdem: „die Seiten der platzierten Bibliothekseinträge kämen dazu“ (Z. 178–179). Damit entscheidet Code, was der Autor im zweiten Zug aufgeschlagen bekommt. Der Block nennt die platzierten Einträge ohnehin, der Autor kann sie also selbst aufschlagen. Die Seite erwähnt den Konflikt nicht.

(b) `memory/project_lco_usp_free_combination.md` (BJ 2026-07-31: „der USP ist gerade dass der LLM-Autor ALL dieses Synthesetechnologien FREI miteinander verbinden und kombinieren kann“). BJ 2026-07-24: „Thinking wird dann nicht-deterministisch entscheiden was im nächsten Zug dem LLM aus der Bibliothek zur Verfügung gestellt wird“ (`memory/project_lco_author_consults_library.md`). `memory/feedback_llm_writes_csound_preamble.md`: Code darf „nie entscheiden, was das LLM sieht“.

(c) Die Zahl der Plätze nicht aus `kvol1–3` ableiten: Entweder offen lassen und die Ergebnisgrenze beim Ergebnis melden (heute verwirft der Host still, `LroControls::refused`), oder eine Grenze mit eigenem Grund nennen. Die Seiten der platzierten Einträge nicht per Code einspeisen; die Nennung im Block genügt.

## 9. Die Systematik der Modulationsquelle übergeht, dass der Autor die Modulation heute schon mitschreibt

(a) Die Systematik (Z. 215–229) behandelt die Zuweisungen TARGET/AMT so, als wäre der Spieler der Einzige, der Modulation verlegt. Der Autor schreibt aber über SET-Zeilen schon Ziele und Beträge der Hüllkurven, LFOs und Drifts. Er wird angewiesen, belegte Ziele zu meiden („An envelope or LFO target that already carries something is THEIRS“), und KNOBS entscheidet, wann das wirksam wird. Offen bleibt: Darf der Autor auch die neuen Zuweisungen von LRO-Reglern setzen? Was geschieht, wenn eine Zuweisung des Spielers und eine SET-Zeile dasselbe Ziel belegen? Wie verhalten sich die neuen Zuweisungen zu KNOBS an/aus? Weiter: Die Quelle gibt nur dann etwas ab, wenn Hand, MIDI-Learn oder Host-Automation den Regler bewegen. Kein Modulator des Synths erreicht die Regler (Z. 211). Das ist in der Wirkung eine Makro-Verknüpfung; die Seite deutet es an („erst die Hand am Regler bewegt das Ziel“), sagt es aber nicht aus. Und die Zeichnung zeigt für jeden der bis zu zwölf Regler ständig ein Zielfeld und einen Betrag, also 24 Bedienelemente, auch wenn nichts zugewiesen ist.

(b) `backend/lco_write.py:649–662`; `src/PluginProcessor.cpp:11541–11546` (Hüllkurven, LFOs und Drifts stehen auf der Liste des Autors). BJ 2026-07-30 zu Reglern auf Vorrat: „es werden nicht zig parameter auf vorrat angezeigt, das geht gar nicht“ (`src/inference/PipeInference.h:78–81`). Er sagte das über Bibliotheksparameter; hier geht es um 24 Felder auf Vorrat. Zeichnungen `fs_shots/lro1200.png`, `lro1300.png`, Spalten TARGET/AMT.

(c) Die Systematik um die Fragen ergänzen, wer die Zuweisungen schreiben darf (Autor, Spieler, beide) und wie Konflikte mit SET-Zeilen und KNOBS aufgelöst werden. Ausdrücklich sagen, dass die Quelle sich nur mit dem Regler bewegt. Zielfeld und Betrag erst bei einer Zuweisung zeigen, oder offenlegen, dass es 24 ständige Felder sind.

## 10. Aufträge zur Wiederverwendung aus dem Juli in der LRO-Zeichnung gebrochen

(a) RESYNTH fehlt in der LRO-Ansicht ganz; in der vorhandenen LRO-Spalte steht es gedimmt. Die RE-PROMPT-Haltungen werden in beiden Ansichten von Zeichen zu Wortknöpfen; um die Größe dieser Zeichen hat BJ im Juli eigens gestritten. Das Prompt-Feld des LRO ist ein Vielfaches des T5-Prompt-Felds derselben Zeichnungsreihe, verlangt war „EXACTLY the T5osc prompt input box“. Die Seite meldet keinen dieser Punkte als Änderung; RE-PROMPT, SNAP und CACHE laufen als „vorhanden“ (Z. 142).

(b) `memory/project_lco_outstanding_workorders.md` §4: „Cache/Resynth shown **disabled, not hidden**, when inapplicable … reuse **t5osc's existing sizes/fonts** — stop inventing new UI“; §8 Nr. 1 und 3b („the LCO stance GLYPHS must be the SAME SIZE as T5osc's“). Vorhandene Spalte: `ui/lro_written_1300x867.png` unten links „RESYNTH Off int ext“, RE-PROMPT als Zeichen. Zeichnung: `fs_panels.py:431–438` (kein RESYNTH, `switch(STANCES…)` als Wörter).

(c) RESYNTH gedimmt in die LRO-Ansicht aufnehmen, die Zeichen der Haltungen beibehalten (Namen höchstens zusätzlich und als eigenes Element markiert) und die Abweichung der Feldgrößen benennen.

## 11. Der Dim Explorer verliert seine große Ansicht und läuft dabei als „vorhanden“

(a) „Die große Ansicht, die heute das Fenster überdeckt, geht darin auf. Ein Balken ist im kleinsten Fenster 1,5 Pixel breit“ (Z. 87). Im kleinsten Fenster bleiben „rund 90 Pixel Höhe für die Balken“ (Z. 119). Das Handbuch beschreibt das Werkzeug als Ziehen einzelner Balken in einer Ansicht über das ganze Fenster. Einen 1,5 Pixel breiten Balken in einem 90 Pixel hohen Streifen einzeln zu ziehen, geht praktisch nicht mehr. Getroffen ist eines der Werkzeuge, mit denen der Oszillator die Sprache verlässt („This bypasses language entirely“).

(b) `resources/akroasys_Guide.html:996` („Drag any bar vertically to apply a per-dimension offset“), `:1005` („Click the DimExplorer to open the full interactive overlay“); `src/gui/MainPanel.cpp:1809` (Overlay); Bild `fs_shots/t51200.png`, Feld DIM EXPLORER.

(c) Die große Ansicht behalten (aus dem Panel heraus zu öffnen) oder den Verlust ausdrücklich als Verlust nennen und nicht als „vorhanden“ führen.

## 12. Sequencer: gezeichnet ist der Fall mit dem geringsten Bedarf, vorhandene Bedienelemente fallen weg

(a) Gezeichnet ist nur Step mit 32 Schritten. Dazu schreibt die Seite selbst, dass „die halbe Fensterhöhe“ reicht (Z. 246); die Zeichnung zeigt also vor allem leere Balkenhöhe. Den Gen-Modus, dessen Monitor sie als den engen Fall ermittelt hat („etwa 160 × 75 Pixel“, Z. 240–241), zeichnet sie nicht: „was er darauf zeigen soll, müsste ich erfinden“ (Z. 247). Der Gen-Modus hat aber vorhandene Elemente, die nur Platz brauchen: Steps/Pulses/Rotation/Evolve mit FIX, Skala, Rng, Drift, Cyc, Density, die Strands S2–S5 mit Rolle, Teilung, Gravity und Oktave, den Monitor selbst. Phrase ist auch nicht gezeichnet. In der Step-Zeichnung fehlen ohne Erwähnung die MIDI-Aktivitätsanzeige und die Knöpfe zum Speichern und Laden von Pattern. Notenwerte und ARP-Modi sind von Zeichen zu Wörtern umgestaltet. Ähnlich in der T5-Ansicht: Das „Synth-Feld“ ENGINE, das laut Z. 53 „mit ins Panel käme“, hat dort keinen LOCK-Knopf mehr.

(b) `ui/seq_gen_1300x867.png` (Gen-Modus heute); `src/gui/SequencerPanel.cpp:591–617` (`midiMonitor`, `seqSaveBtn`, `seqLoadBtn`); `fs_panels.py:454–491` (keines davon; Z. 478 und 488 Wörter statt Zeichen); `src/gui/WaveformDisplay.h:16–27` (LOCK im Wellenform-Feld); Bild `fs_shots/t51300.png`, Feld ENGINE.

(c) Den Gen-Modus mit seinen vorhandenen Elementen auf der vollen Fläche zeichnen. Vorhandene Bedienelemente nicht still weglassen oder umgestalten; wo etwas wegfällt oder sich ändert, steht es in der Tabelle.

## 13. Aussagen, die als geprüft dastehen und es nicht sind

(a)
- „Im Code nachgesehen: die Kurve des A/B-Reglers, die Bänder der Injektion, was das Backend zurückgibt …“ (Z. 299–300). Beim Übergangsschritt der Injektion (Befund 3), bei dem, was das Backend zurückgibt (Befund 4), und bei der Rechenfolge (Befund 2) steht auf der Seite das Gegenteil des Codes.
- „Tastatur und MIDI spielen weiter“ (Z. 29) steht als Tatsache da und fehlt in der Liste „Nicht geprüft“ (Z. 302–304). Die gebaute Seitenansicht vom 18.12. hatte genau dort einen Fehler: Nach `giveAwayKeyboardFocus()` blieb `MainPanel::keyPressed` ohne Tasten.
- „Das Fullscreen-Panel des LRO ist bereits ein vollständiges Fenster“ (Z. 251), siehe Befund 1.
- Die Tabelle in §8 meldet 18-mal „passt“. Gemessen sind ausschließlich Überläufe, Überlappungen und Schriftgrößen. Für die inhaltlichen Aussagen steht dort nichts.

(b) Seite Z. 29, 251, 284–304; `ACTIVE_WORKORDERS.md:1162`, Nr. (4).

(c) „Im Code nachgesehen“ nur für das, was nach einer Korrektur stimmt; Z. 29 in „Nicht geprüft“ aufnehmen. Die Tabelle „passt“ als das bezeichnen, was sie ist (Geometrie), oder kürzen.

## 14. „Fullscreen, wie EXAKT beauftragt“: wieder eine eigene Abweichung

(a) Die Statuszeile bleibt stehen, nach eigener Wahl („Das ist von mir“, Z. 31). Als Begründung dient ein Vorbild, das das Gegenteil tut: „die vorhandene große Ansicht des Dim Explorer legt ihren Schleier auch über sie“ (Z. 32). Der Knopf, der das Panel öffnet („Ein Knopf im Kopf der Oszillatorspalte“, Z. 27), ist nirgends gezeichnet, obwohl der Spaltenkopf schon im kleinsten Fenster voll ist. Für den Sequencer fehlt jede Angabe, wie er sich öffnet.

(b) BJ 2026-12-19: „ein - wie EXASAKT VON MIR BEAUFTRAGT - Fullscreenpanel“ (`ACTIVE_WORKORDERS.md:1200`). Bild `ui_min/t5osc_1200x800.png`, Kopf der Spalte.

(c) Das Panel über das ganze Fenster zeichnen. Die Statuszeile höchstens als markierte Variante daneben. Den Öffnen-Knopf für jede der drei Ansichten in der echten Kopfzeile zeichnen.

## 15. Sprache der Seite

(a) „Karte“ steht für zwei verschiedene Dinge: die Anzeige POSITION (Z. 83, 303) und die Spalte mit HEARD/OPENED (Z. 144, 278). „Regal“ (Z. 278) wird auf dieser Seite nicht eingeführt; die Zeichnung sagt INSTRUMENTS. Rechtfertigungen, die keine Information für BJ tragen: Z. 77 („wie Sie es … festgelegt haben“), Z. 184–185 (Vorwegnahme seines Einwands vom 31.07.), Z. 246–247 (Begründung, warum Gen fehlt).

(b) Seite an den genannten Zeilen. CLAUDE.md (global), Verbot Nr. 2 zu nicht eingeführten Begriffen; „Reporting: result, not workshop diary“.

(c) Ein Wort für eine Sache; nur Begriffe, die BJ kennt oder die auf der Seite eingeführt werden; die Rechtfertigungssätze streichen.

---

## Geprüft und nichts gefunden

- Marken A und B bei 14,6 % und 85,4 % des Regelwegs entsprechen der Kurve des Parameters (`src/PluginProcessor.cpp:2114–2130`).
- Zwei Griffe im Modus Layer gibt es (`src/gui/PromptPanel.cpp:3777–3792`).
- Die Bänder von Combo 1–3 als Anteile der Modelltiefe stimmen (`PromptPanel.cpp:3908–3910`).
- Die Namen der sieben Haltungen stimmen (`PromptPanel.cpp:559–568`). VAR none/last/auto gibt es (`:413`), ebenso `getLastSeed` und das Kategoriemenü des Würfels per Rechtsklick (`src/gui/PromptPairDice.h:17`).
- Die sechs Bibliotheksnamen im Regal sind genau die Einträge mit `curated` in `backend/lco_library.json`; „115 entries“ stimmt (47 + 51 + 17).
- `MainPanel` ist `DragAndDropContainer` (`src/gui/MainPanel.h:24`). `kvol1–3` und die drei Relationen a + b, a through b, a > b stehen in `backend/lco_write.py:534–559`. `LroControls::refused` gibt es. `revise` steht im Plan, nicht im Backend. `lro_p1a … lro_p3d` gibt es.
- Die Zielnamen in den Zeichnungen (Rev Mix, Dly Time, Noise Lvl, Drift1 Amt, ENV1 Amt, Pitch) gibt es in `src/dsp/BlockParams.h:728–746`.
- Kein „Depth“, durchweg „Amt“. Alle Beschriftungen sind englisch. In keiner Zeichnung stehen Erklärzeilen oder ein Csound-Fenster.
- Die Bildgrößen (1200 × 780, 1300 × 847, 2400 × 1580) passen zu den angegebenen Flächen. Das Verhältnis Fullscreen zu Erweiterungspanel im kleinsten Fenster liegt bei 2,07.
- Das Erweiterungspanel in §7 steht als Alternative daneben, wie BJ es verlangt („ALS ALTERNATIVE“). Dass die Seite zu ihm hinlenkt, habe ich nicht gefunden; die Vergleichstabelle ist sachlich.
- Die LRO-Ansicht bringt BJs drei genannte Inhalte als Zeichnung: Regal mit vorhandenen und eigenen Instrumenten, Plätze mit Anweisung im Prompt-Feld, Regler als Quelle mit Zielfeld. Die Anweisung bleibt freier Text an den Autor; ein Schalter für parallel/seriell wird nicht vorgeschlagen.
- Die Strecke A/B im Modus Linear stellt Linear nicht hintan: Sie steht an erster Stelle, ist ausgewählt und nimmt die volle Breite ein.
