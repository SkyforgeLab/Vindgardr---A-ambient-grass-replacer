# Pine Needle Particles – Zusammenfassung für Claude

## Ziel
GPU-Partikelsystem für herumwehende Kiefernnadeln in Community Shaders, gebunden an echte
Kiefern-Bäume in der Welt (NICHT als globaler Wettereffekt) – Nadeln erscheinen nur dort, wo
tatsächlich Kiefern stehen, damit z. B. Whiterun oder baumlose Bergkuppen nicht plötzlich Nadeln
durch die Luft wehen sehen.

## Architektur (fertig, Basis für spätere Features wie Fireflies)
- **Emitter-Erkennung**: `RE::TES::ForEachReferenceInRange` über den kompletten Zellraster um den
  Spieler, Filter auf `TESObjectTREE` + Nif-Pfad-Whitelist für Kiefernmodelle
  (`TreePineForest0X.nif`, `PineShrub0X.nif` etc.), nur `Is3DLoaded()`-Bäume.
- **GPU-Partikelpool**: `RWStructuredBuffer<Particle>`, `alignas(16)`-Struct exakt byte-gleich in
  C++ (`PineNeedles.h`), Compute Shader (`PineNeedleUpdateCS.hlsl`) und Vertex Shader
  (`PineNeedleVS.hlsl`) – keine Reflection, kein automatisches Padding.
- **Rendering**: eigener Draw-Call in `Deferred::DeferredPasses()`, echtes Tiefentesting gegen
  `kMAIN`-Depth-Buffer, `DrawInstanced(6, kNumParticles, 0, 0)` ohne Vertex-/Index-Buffer.
- **Windkopplung**: nutzt dieselbe `WindField::SampleBend`/Windrichtungs-Logik wie das Gras.

## Der große Bug: "verdoppelte Nadel"
Nadeln wirkten zeitweise wie verdoppelt/gespalten. Ursache war **keine** Rendering-Sache, sondern
eine **numerische Instabilität in der Drag-Integration**: Der quadratische Drag-Term war beim
Referenz-Demo (kleine "Meter"-Skala) stabil, wurde aber auf Skyrims ~70-Einheiten-pro-Meter-Skala
instabil. Fix: der kraftbasierte Drag-Term wurde durch ein `saturate()`-geklemmtes Lerp zur
Windgeschwindigkeit ersetzt, das nicht überschießen kann – unabhängig von der Skala. **Dieser Fix
darf bei künftigen Änderungen nicht rückgängig gemacht werden.**

## Phase 7 – Organische Bewegung (Nachbesserung)
Nach einem Abgleich mit einer eigenen 8-Punkte-Checkliste für organische Partikelbewegung wurden
drei Baustellen bearbeitet:

**7a. Individuelle Größenvariation (fertig, deployed)**
- Neues Feld `scale` (0.6–1.4, einmalig beim Spawn gewürfelt) im `Particle`-Struct.
- Beeinflusst Quad-Größe im VS und aerodynamisches Verhalten im CS: größere/schwerere Nadeln
  reagieren schwächer auf Wind und fallen schneller.
- Struct wuchs von 80 auf 96 Byte (16-Byte-Alignment) → C++-Änderung, brauchte vollen Neustart.

**7b. Kronenförmiger Spawn-Bereich (fertig, deployed)**
- Vorher spawnten Nadeln in einem gleichförmigen Zylinder um den Baum. Jetzt ist der horizontale
  Spawn-Radius eine Funktion der Höhe (nahe 0 am Stammfuß, ansteigend im unteren Drittel, leicht
  wieder abfallend zur Spitze) – nähert sich einer kegelförmigen Baumkrone an statt eines
  Zylinders.

**7c. Boden-Kontakt/Ruheverhalten (implementiert, GETESTET, dann WIEDER ENTFERNT)**
- Sollte Nadeln nach der Landung in drei Zustände versetzen: liegenbleiben ("stuck"),
  langsam weiterwandern ("wander"), gelegentlich hüpfen ("hop", stärker bei Windböen).
- Wurde umgesetzt und im Spiel getestet, sah aber nicht überzeugend aus – **auf ausdrücklichen
  Wunsch des Nutzers wieder rückgängig gemacht.**
- Das zugehörige Struct-Feld `groundState` wurde NICHT wieder entfernt (bleibt ungenutzt/reserviert
  auf 0), um nicht noch eine Struct-Layout-Änderung/Neustart ohne funktionalen Nutzen zu erzwingen.

## Weitere Korrektur: Fallverhalten/Schwerkraft
Nutzer bemerkte (mit Skizze) einen Physik-Fehler: Nadeln flogen in einem flachen "Balken" auf
konstanter Höhe, statt über ihren Flug wirklich nach unten zu sinken – schwerere/größere Nadeln
sollten dabei schneller fallen als leichte. Ursache: Der Drag-Term zieht die Geschwindigkeit jeden
Schritt Richtung `wind`-Ziel, dessen Z-Komponente aber hart auf 0 gesetzt war – der Drag hat damit
aktiv jede von der Schwerkraft hinzugefügte Abwärtsgeschwindigkeit wieder aufgehoben (da das
horizontale Windziel mit ~220 Einheiten/s dominiert). Fix: eine per-Partikel-Sinkgeschwindigkeit
(`TERMINAL_FALL_SPEED_BASE * p.scale`, größere/schwerere Nadeln fallen schneller) wird in die
Z-Komponente des Windziels eingerechnet statt sie bei 0 zu belassen. Reiner Shader-Fix (F2 →
Clear Shader Cache reicht, kein Neustart nötig).

## Versuch und verworfen: texturierte Sprite-Nadeln
Es wurde probiert, die prozeduralen Diamant-Quads durch ein echtes Alpha-Cutout-Sprite
(`PineNeedleSprite.dds`, aus Skyrims eigener `treepineforestbranchcomp.dds` per BSArch
ausgeschnitten) zu ersetzen. Sah im Spiel schlechter aus – bei der Partikel-Größe/Entfernung wurde
die einzelne Mip-Stufe der Textur zu einem unscharfen/aliasing-behafteten grünen Fleck statt einer
klaren Nadelform ("ein Halm, der rotierte" laut Nutzer). **Vollständig zurückgebaut**: VS/PS wieder
auf Diamant-Quad + prozeduralen Verjüngungsverlauf + Flachfarbe (`NEEDLE_COLOR`), Textur-/Sampler-
Ladecode aus `PineNeedles.h/.cpp` entfernt, DDS aus Quellbaum und beiden deployten Instanzen
gelöscht.

## Aktueller Status
- Phasen 1–6 (Grundsystem) sowie 7a und 7b sind fertig, deployed und bestätigt funktionierend.
- 7c (Boden-Zustände) ist implementiert gewesen, aber bewusst wieder entfernt.
- Fallverhalten/Terminal-Geschwindigkeit-Fix ist eingebaut.
- Offen/zurückgestellt (niedrigere Priorität, nicht blockierend): Wind-Wirbel/Rotationskomponente,
  echtes Mehrfach-Zeitskalen-Rauschen (aktuell nur ein Hash-Rauschterm), Gegenlicht-Glow +
  Distanz-/Nebel-Alpha-Falloff.

## Kritische Dateien
- `src/Features/PineNeedles.h/.cpp`
- `features/Pine Needles/Shaders/PineNeedles/PineNeedleUpdateCS.hlsl`
- `features/Pine Needles/Shaders/PineNeedles/PineNeedleVS.hlsl`
- `features/Pine Needles/Shaders/PineNeedles/PineNeedlePS.hlsl`
- `src/Deferred.cpp` (Draw-Call-Injection)
- `src/Globals.h` / `src/Feature.cpp` (Feature-Registrierung)

## Wichtige Lektion für künftige Arbeit an diesem/ähnlichen Systemen
Der "doppelte Nadel"-Bug wurde erst durch **gezieltes Isolieren einer einzelnen Variable** (die
Drag-Integration einzeln fixieren und beobachten) gefunden, nachdem viele geratene Einzeländerungen
nichts gebracht hatten. Diese Technik (eine Sache ändern, Rest exakt konstant halten, live prüfen)
hat sich in diesem Projekt wiederholt als der einzige zuverlässige Weg erwiesen, hartnäckige
visuelle Bugs zu finden – zuletzt auch beim Wind-Field-Gras-Bug (Backup-Diff-Vergleich) und beim
Fireflies-Höhen-Bug.
