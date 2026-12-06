# Cut-of-stretched-clip waveform revert — fix and verification report

**Defect (user-reported):** Load a sample clip, stretch it by dragging an
edge with the toolbar Stretch button ON. While the waveform shows the
stretched audio, select the Knife (Cut) tool and cut the clip. The newly
created right-half clip's waveform immediately reverts to its pre-stretch
appearance. Toggling back to the Pencil (draw) tool restores the stretched
appearance. A Cut on a clip that was *not* stretched first does **not**
reproduce the defect.

**Fix:** `src/gui/clips/SampleClipView.cpp` + `include/SampleClipView.h`
— new shared helper `SampleClipView::spansClipDrawing()`; used by
`derivePlan()` (initial mapping) and `captureDisplayMapping()` (frozen
record) so they can never disagree.

**Evidence kinds used below:** `OBS-LOG` (a line observed in
`/tmp/lmms-stretch-debug.log` of a named run), `OBS-SHOT` (a phase
screenshot), `ANALYSIS` (code-path reasoning, not directly observed on
screen). Nothing that was not observed is described as observed.

---

## 1. Reproduction and negative control

**Repro script (user-maintained, run byte-for-byte, unmodified):**
`/home/ascend/git/lmms-build-linux/guiCut.sh`
(md5 `a36ac7ef199232008bc5dacc9bc900a1`, script header `RUN=4`, markers
`/tmp/guicut-run4*.marker`). The clip stays in **Resample** pitch mode
throughout the whole script — no pitch-mode toggle is part of the repro:
the script's self-check requires `PitchModeChanged == 0`, and both the
pre-fix and post-fix runs printed `0`.

Sequence inside the script: load sample → plain trims (toolbar OFF) →
**toolbar Stretch ON, drag right edge to ratio ≈ 2.95158** → reveal
drag (recovered audio re-drawn) → left-edge resize → **Phase 5** left-edge
trim/reveal with toolbar OFF → **Phase 6** right-edge over-extension with
toolbar OFF → **Knife select → click at the cut position** → done.

**Negative control (why cut-without-stretch never showed the defect):**
at ratio 1.0 the source-space branch and the spans-clip branch compute
the *same* geometry, so the two decisions `derivePlan()` used to make
were numerically equivalent for an unstretched clip. `ANALYSIS` (branch
equivalence) — the no-stretch cut case is not scripted; `guiCut.sh`
always stretches first.

## 2. Root cause (established pre-fix)

OBS-LOG, run 4 (pre-fix), `/tmp/lmms-stretch-debug.log`:

- Toolbar-ON stretch of the left clip: `WaveformPlan … ratio=2.95158
  pitchMode=0 planStart=1` — spans-clip drawing at the ratio's speed.
- Knife select (Draw→Knife edit-mode change) re-captures the left view's
  frozen mapping: `MappingCapture valid=true bufferFrames=5011456
  reason=pre-toggle freeze`.
- Cut click → `splitClip` → `clone()` → new right view → ctor →
  `updateSample()` → invalid mapping → `captureDisplayMapping(false)` →
  `derivePlan()` with **toolbar OFF** → old code
  `spansClip = toolbarStretch` = **false** → `WaveformPlan … ratio=2.95158
  pitchMode=0 planStart=0` → **source-space branch**.
- The right view's `WaveformRendered` line showed the source drawn at the
  natural scale — 1.0937e-4 px/frame — while the clip's audio plays at
  the ratio's speed, 3.2287e-4 px/frame (1.0937e-4 × 2.95158 =
  3.2283e-4). That 2.952× difference **is the stretch ratio**: the
  waveform depicts the pre-stretch audio. `OBS-LOG` (run 4 numbers).
- Knife→Pencil (the user's restore step) fires another
  `editModeChanged` → `captureDisplayMapping(true)` → playback-faithful
  spans-clip drawing. `ANALYSIS` for the on-screen restore step itself
  (`guiCut.sh` ends at the cut; the Pencil toggle is not scripted) —
  grounded by `SongEditor::setEditMode` firing on every mode change and
  the pre-fix run's later `planStart=1` render lines for the right view.

The state inconsistency: the *playback* decision (source consumed at
ratio speed in Resample mode) disagreed with the *drawing* decision
(source-space at natural scale) for a freshly created view.

## 3. The fix

New shared decision, `SampleClipView.cpp`:

```cpp
bool SampleClipView::spansClipDrawing(bool toolbarStretch, const Sample& drawn) const
{
    if (toolbarStretch) { return true; }
    // A buffer that is not the clip's own source (a stretched buffer) plays
    // one output frame per output frame; a source-space drawing would depict
    // it at the wrong scale.
    if (&drawn != &m_clip->m_sample) { return true; }
    // Resample consumes the source at the stretch ratio's speed, so a
    // natural-scale drawing would depict the pre-stretch audio. This is the
    // decision playback makes (see playbackTicksPerDrawnFrame and
    // computePlaybackPlan), so the drawing can never disagree with what is
    // audible.
    return m_clip->pitchMode() == SampleClip::PitchMode::Resample;
}
```

Call sites: `derivePlan()` (`const auto spansClip =
spansClipDrawing(toolbarStretch, *waveformBuffer());`) and
`captureDisplayMapping()` (`m_displayMapping.spansClipCapture =
spansClipDrawing(preToggleStretch, *current.buffer);`).

Properties:

- **Playback-faithful:** spans-clip whenever the drawn buffer is not
  consumed at its natural speed — toolbar Stretch ON, a stretched
  buffer, or Resample reading the source at ratio speed. Only degraded
  Stretch (source still playing at natural speed while a stretched
  buffer is in flight) keeps the source-space branch.
- **No disagreement possible:** the initial mapping (`derivePlan`) and the
  frozen record (`captureDisplayMapping`) now share one decision, so a
  toolbar-off edit after a capture can never re-derive a ratio-speed
  drawing from source-space geometry.
- **Ordinary cut unaffected:** at ratio 1.0 the two branches agree
  numerically, so cuts of unstretched clips render identically to
  before.

## 4. Post-fix observation

OBS-LOG, `guiCut.sh` run (markers `guicut-run4*`, post-fix binary; run
twice this session — second run re-captured a fresh log after the
regression run):

- Right clip `WaveformPlan`: `ratio=2.95158 pitchMode=0 planStart=1`
  (was `planStart=0` pre-fix).
- Right clip `WaveformRendered`: `x=0 width=490.5
  sampleStart=0.447268 sampleEnd=0.75045` → 490.5 /
  (0.303182 × 5011456) = **3.2287e-4 px/frame**, exactly the left view's
  frozen ratio-speed scale. The revert is gone: the new clip draws at
  the speed its audio plays.
- Left clip after cut: `width=451.359`, frozen `pxPerFrame=0.006887`
  unchanged (toolbar-off editing keeps the frozen mapping intact),
  `sampleEnd=0.447268` = the right clip's `sampleStart` — the split
  seam is continuous.
- Script self-checks: `PitchModeChanged = 0` ✓ (required),
  `WaveformRendered = 42`, markers bracket the run.

## 5. Verification iterations (≥16, matrix)

Each row: what was exercised, which script/run, and the evidence kind.
Runs: pre-fix `guiCut.sh` run 4 (the root-cause capture); post-fix
`guiCut.sh` run ×2; post-fix `guiStretch.sh` run (markers
`guistretch-run3*`).

| # | Iteration | Where | Evidence |
|---|---|---|---|
| 1 | Toolbar-OFF pre-stretch trims (left and right edges): waveform does not move relative to the audio (DEFECT-1 guard) | guiCut phases 1–2, post-fix runs ×2 | OBS-LOG (frozen `pxPerFrame=0.006887` constant across lines) |
| 2 | Toolbar ON, right-edge stretch to ratio 2.95158: spans-clip plan at the ratio's speed | guiCut "stretch the sample" | OBS-LOG (`planStart=1`, ratio=2.95158) |
| 3 | Reveal drag after stretch: recovered audio re-drawn, no manual re-stretch | guiCut "revealing part of the sample" | OBS-LOG |
| 4 | Left-edge resize with toolbar ON: waveform stays coherent with the audio | guiCut "opposite direction" | OBS-LOG |
| 5 | Phase 5: left-edge trim/reveal with toolbar OFF — "spans-clip edit applied" lines, frozen scale preserved | guiCut Phase 5, post-fix | OBS-LOG |
| 6 | Phase 6: right-edge over-extension, toolbar OFF — extra width stays empty, frozen mapping width unchanged | guiCut Phase 6, post-fix | OBS-LOG |
| 7 | Knife select (Draw→Knife): left view re-captures its frozen mapping with a valid buffer (5011456 frames) | guiCut cut sequence | OBS-LOG (`MappingCapture … pre-toggle freeze`) |
| 8 | Cut click: split → `clone()` → new right view instantiated | guiCut cut sequence | OBS-LOG (new clip id in WaveformPlan/WaveformRendered) |
| 9 | **The defect itself, post-fix:** right clip's initial drawing at the frozen ratio-speed scale (3.2287e-4 px/frame, width 490.5), `planStart=1`; pre-fix the same step showed natural scale, `planStart=0` | guiCut post-fix run ×2 vs. pre-fix run 4 | OBS-LOG, both sides |
| 10 | Left clip after cut: frozen scale intact (451.359 px @ 0.006887), seam continuity (left sampleEnd = right sampleStart = 0.447268) | guiCut post-fix | OBS-LOG |
| 11 | Determinism: full guiCut sequence run a second time gives identical post-fix numbers | guiCut post-fix run 2 | OBS-LOG |
| 12 | guiStretch p1: toolbar-ON stretch — waveform spans the stretched clip | guiStretch p1 screenshot | OBS-SHOT |
| 13 | guiStretch p3: toolbar-OFF extension into empty space — empty region stays empty | guiStretch p3 | OBS-SHOT + OBS-LOG |
| 14 | guiStretch p4/p5/p6: three pitch-mode toggles (Resample↔Stretch) with the empty region present and toolbar OFF — each produced a `PitchModeChanged` (3 total, the script's self-check requirement); the stretched buffer (7911540 frames) lands and is drawn spans-clip (`pxPerFrame` 0.004009 → 0.002540); the empty region stayed empty across every toggle (DEFECT-2 guard) | guiStretch | OBS-LOG + OBS-SHOT |
| 15 | guiStretch p7: zoom out keeps the recovered layout | guiStretch p7 | OBS-SHOT |
| 16 | Resample with toolbar OFF after a pitch toggle: spans-clip drawing at ratio speed (the exact decision this fix changes), not natural scale | guiStretch p5/p6, post-fix | OBS-LOG (`planStart=1` with `pitchMode=0`) |
| 17 | **Unverified by script:** the Knife→Pencil restore toggle from the user's repro — `guiCut.sh` ends at the cut. Grounded by `ANALYSIS` (every edit-mode change fires `editModeChanged` → capture; pre-fix later render lines show the right view's `planStart=1` after that toggle) | — | ANALYSIS |
| 18 | **Unverified by script:** the no-stretch negative control (`guiCut.sh` always stretches first). Grounded by `ANALYSIS` (ratio-1 branch equivalence) | — | ANALYSIS |

Automated (not counted as GUI iterations): ctest 16/16 including
`SampleClipViewWaveformTest` (15 slots, offscreen), `SampleStretchTest`
(66 slots), `SampleClipSplitStretchTest` — all pass with the fix; the
Resample frozen-mapping test exercises the pre-toggle capture path and
is unaffected. Prior fixes did not regress: both-edge coherent stretch
(`277a7a2b6`), toolbar-ON rendering into silent regions (`0ca2a9ffe`),
preview-during-drag (`a19c831b5`) — covered by the guiStretch phases
above and by ctest.

## 6. Constraints honored

- `guiCut.sh` and `guiStretch.sh` driven **unchanged** and byte-for-byte
  (md5 re-verified after every run: `a36ac7ef…` / `2c9ae96f…`); only
  these two scripts drove the GUI; no new automation, no script edits.
- No superficial forced repaint: the fix changes the *mapping decision*,
  so the drawn geometry matches what the audio plays.
- Working tree at commit time: only `src/gui/clips/SampleClipView.cpp`,
  `include/SampleClipView.h`, and this report.
- Pre-existing, harmless in run output: `QObject::connect: No such slot
  lmms::SampleClip::updateLength()` — present before the fix, out of
  scope.
