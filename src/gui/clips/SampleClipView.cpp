/*
 * SampleClipView.cpp
 *
 * Copyright (c) 2005-2014 Tobias Doerffel <tobydox/at/users.sourceforge.net>
 *
 * This file is part of LMMS - https://lmms.io
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public
 * License along with this program (see COPYING); if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301 USA.
 *
 */
 
#include "SampleClipView.h"

#include <QApplication>
#include <QMenu>
#include <QPainter>

#include "lmmsconfig.h"

#include "AudioEngine.h"
#include "FileDialog.h"
#include "GuiApplication.h"
#include "AutomationEditor.h"
#include "embed.h"
#include "FontHelper.h"
#include "PathUtil.h"
#include "SampleClip.h"
#include "SampleThumbnail.h"
#include "StretchDebug.h"
#include "Song.h"
#include "SongEditor.h"
#include "StringPairDrag.h"
#include "TrackContainerView.h"
#include "TrackView.h"

namespace lmms::gui
{


SampleClipView::SampleClipView( SampleClip * _clip, TrackView * _tv ) :
	ClipView( _clip, _tv ),
	m_clip( _clip ),
	m_paintPixmap(),
	m_paintPixmapXPosition(0)
{
	// update UI and tooltip
	updateSample();

	// track future changes of SampleClip
	connect(m_clip, SIGNAL(sampleChanged()), this, SLOT(updateSample()));

	connect(m_clip, SIGNAL(wasReversed()), this, SLOT(update()));

	// The waveform geometry depends on the toolbar's Stretch edit mode, which
	// is pure view state: toggling it changes no model, so no model signal
	// would ever reach this view. Listen for the edit-mode change directly.
	// The handler is the ONLY code the toolbar toggle may run, and it never
	// re-derives the waveform from the clip's live state on an ON -> OFF
	// transition -- it freezes what is on screen (see onEditModeChanged).
	if (auto* songEditor = getGUI() ? getGUI()->songEditor() : nullptr)
	{
		connect(songEditor->m_editor, &SongEditor::editModeChanged,
			this, &SampleClipView::onEditModeChanged);
	}

	setStyle( QApplication::style() );
}

SampleClipView::~SampleClipView() = default;

void SampleClipView::updateSample()
{
	update();

	// Detect a sample buffer replacement: the frozen mapping may point at a
	// Sample that is no longer the clip's current one. When the clip's own
	// source sample is replaced the old Sample object is destroyed and the
	// raw pointer dangles; a frozen stretched buffer is kept alive by
	// m_displayMappingOwner and is unaffected. A mapping that has neither an
	// owner nor a match against the current sample is stale and must be
	// invalidated before anything else reads it.
	const auto& currentSample = m_clip->m_sample;
	const auto currentSize = currentSample.sampleSize();
	const auto bufferReplaced = m_displayMapping.valid
		&& m_displayMapping.buffer != nullptr
		&& m_displayMapping.buffer != &currentSample
		&& !m_displayMappingOwner;
	if (bufferReplaced)
	{
		StretchDebug::instance().logSampleLifecycle(
			makeClipId(m_clip), "buffer replaced", currentSize, false,
			"frozen mapping pointed at a previous sample; invalidating");
		m_displayMapping = DisplayMapping{};
		m_displayMappingOwner.reset();
	}
	else if (currentSize > 0 && m_displayMapping.valid)
	{
		StretchDebug::instance().logSampleLifecycle(
			makeClipId(m_clip), "sampleChanged", currentSize, true,
			"frozen mapping still valid");
	}

	// Keep the display mapping in step with legitimate edits only:
	// - Toolbar ON: an explicit stretch commit (or any edit that changed the
	//   clip's audible content) re-derives the spans-clip mapping, so the
	//   next ON -> OFF freeze captures the freshly stretched waveform.
	// - Toolbar OFF: only source-space edits (trims) may move the drawn
	//   source window, and only at the frozen natural scale. The buffer and
	//   the width in ticks are preserved; nothing is re-derived from the
	//   clip's length or pitch mode.
	// A toolbar toggle never reaches this path: onEditModeChanged handles it
	// and deliberately does not call updateSample on ON -> OFF.
	const TrackContainerView* tcv =
		m_trackView ? m_trackView->trackContainerView() : nullptr;
	const auto toolbarStretch = tcv && tcv->stretchMode();
	if (toolbarStretch || !m_displayMapping.valid)
	{
		captureDisplayMapping();
	}
	else
	{
		// Toolbar OFF with a frozen mapping: reconcile it with the buffer the
		// clip currently plays. The live buffer is resolved exactly the way
		// playback resolves it (a valid stretched buffer in Stretch pitch
		// mode, the source otherwise), so the display can never disagree with
		// what is audible:
		// - Same buffer: an ordinary edit of the frozen drawing. A spans-clip
		//   capture follows the clip's audible window at the frozen
		//   pixels-per-frame scale -- revealed audio becomes visible at its
		//   correct source-time position, and extending the clip beyond the
		//   buffer's end leaves the extra width empty instead of stretching
		//   the drawing to fill it. A source-space mapping follows the clip's
		//   retained source range at the natural scale.
		// - The clip now plays its source again: the frozen stretched buffer
		//   stopped matching (a trim changed the retained source range and a
		//   trim deliberately never re-stretches, or the pitch mode moved
		//   away from Stretch). Which transformation the drawing must follow
		//   depends on WHY the clip plays its source -- the same decision
		//   playback makes, so the display can never disagree with what is
		//   audible. See the switch-to-source branch below.
		// - A stretched buffer the frozen mapping does not draw: either a
		//   stretch landed while frozen, or a previously discarded stretched
		//   buffer became valid again (extending the clip back over the
		//   source range it was built from resurrects it, because a trim
		//   never re-stretches: while the retained range is narrowed the
		//   clip plays the source, and once the range matches the original
		//   stretch key again the original stretched buffer plays). Switch
		//   the frozen mapping to that buffer at its playback-faithful
		//   scale: a stretched buffer always plays one output frame per
		//   output frame, so its frozen scale is 1 / outputFramesPerTick()
		//   ticks per frame and its drawn window is exactly the range
		//   playback reads. Capturing a spans-clip mapping from the clip's
		//   length instead would stretch the time scale whenever the buffer
		//   does not span the clip -- the resurrection case -- i.e. it
		//   would slow the drawing down, which toolbar-off resizing must
		//   never do.
		const Sample* liveDrawn = &m_clip->m_sample;
		if (m_clip->pitchMode() == SampleClip::PitchMode::Stretch)
		{
			if (const auto stretched = m_clip->stretchedSample())
			{
				liveDrawn = stretched.get();
			}
		}

		// A pitch-mode transition changes the speed at which the very same
		// buffer is consumed: Resample reads the source at the ratio's speed,
		// degraded Stretch reads it at its natural speed. An ordinary edit
		// (a trim, an extension) never does, which is why the same-buffer
		// branch below deliberately preserves the frozen scale -- but a
		// mapping captured under another pitch mode carries a scale that no
		// longer matches what is audible, and keeping it would draw the
		// previous mode's transformation. Such a mapping is re-derived by the
		// branch that makes the same decision playback does.
		const auto pitchModeChangedSinceCapture
			= m_displayMapping.pitchModeAtCapture >= 0
			&& m_displayMapping.pitchModeAtCapture
				!= static_cast<int>(m_clip->pitchMode());

		if (m_displayMapping.buffer == liveDrawn && !pitchModeChangedSinceCapture)
		{
			if (m_displayMapping.spansClipCapture)
			{
				refreshSpansClipMapping();
			}
			else
			{
				// Only source-space edits of the clip's own sample may move
				// the frozen source window. Re-deriving a spans-clip capture
				// from source-space geometry would collapse the stretched
				// scale; re-deriving a source-space mapping from spans-clip
				// geometry would stretch it.
				refreshSourceSpaceMapping();
			}
		}
		else if (liveDrawn == &m_clip->m_sample)
		{
			// The clip plays its source, either because it stopped playing a
			// stretched buffer or because the pitch mode changed while the
			// source stayed drawn. The transformation the
			// drawing must follow is the one playback actually uses, which
			// depends on the pitch mode:
			//
			// - Stretch mode (degraded fallback: the frozen stretched buffer
			//   stopped matching -- a trim changed the retained source range
			//   and a trim deliberately never re-stretches): playback plays
			//   the source at its natural speed, so the display re-derives an
			//   ordinary source-space drawing at the natural scale -- the same
			//   transformation the toolbar-OFF drawing uses without a frozen
			//   mapping. Re-capturing a spans-clip mapping here would instead
			//   draw the source at the stretch ratio's speed across the clip,
			//   a transformation nothing plays; keeping the stale stretched
			//   drawing would show waveform in regions that now play silence.
			//
			// - Resample mode (the pitch mode moved away from Stretch):
			//   playback consumes the source at the ratio's speed across the
			//   clip's audible range, so the display switches to a spans-clip
			//   mapping at exactly that ratio speed -- the same transformation
			//   the toolbar-ON drawing uses. The width is derived from the
			//   audible window in the source, never from the clip's length, so
			//   regions beyond the source's end stay empty instead of the
			//   drawing being stretched or slowed down to fill them. This is
			//   what keeps a pitch-mode toggle from stretching the waveform
			//   across empty clip regions while the toolbar is OFF.
			m_displayMapping.buffer = &m_clip->m_sample;
			m_displayMappingOwner.reset();
			if (m_clip->m_sample.sampleSize() <= 0)
			{
				m_displayMapping = DisplayMapping{};
			}
			else if (m_clip->pitchMode() == SampleClip::PitchMode::Resample)
			{
				m_displayMapping.spansClipCapture = true;
				const auto mapping = m_clip->waveformMapping(m_clip->m_sample);
				const auto windowFrames
					= (static_cast<double>(mapping.sampleEnd)
						- static_cast<double>(mapping.sampleStart))
					* m_clip->m_sample.sampleSize();
				m_displayMapping.sampleStart = mapping.sampleStart;
				m_displayMapping.sampleEnd = mapping.sampleEnd;
				m_displayMapping.widthInTicks = windowFrames
					* m_clip->outputFramesPerSourceFrame()
					/ m_clip->outputFramesPerTick();
				// Set the playback-faithful anchor here as well so a
				// degenerate window (refreshSpansClipMapping early-returns
				// before anchoring) cannot leave a stale one behind.
				m_displayMapping.xInTicks = std::max(0.0,
					static_cast<double>(m_clip->startTimeOffset()));
				m_displayMapping.startTimeOffsetAtCapture = m_clip->startTimeOffset();
				// refreshSpansClipMapping() re-derives the same window at the
				// ratio-speed scale captured above, re-applies the anchor and
				// logs the transition.
				refreshSpansClipMapping();
			}
			else
			{
				m_displayMapping.spansClipCapture = false;
				refreshSourceSpaceMapping();
			}
		}
		else
		{
			const auto stretchedOwner = m_clip->stretchedSample();
			const auto mapping = m_clip->waveformMapping(*liveDrawn);
			const auto windowFrames
				= (static_cast<double>(mapping.sampleEnd)
					- static_cast<double>(mapping.sampleStart))
				* liveDrawn->sampleSize();
			m_displayMapping.buffer = liveDrawn;
			m_displayMappingOwner = stretchedOwner;
			m_displayMapping.spansClipCapture = true;
			m_displayMapping.sampleStart = mapping.sampleStart;
			m_displayMapping.sampleEnd = mapping.sampleEnd;
			m_displayMapping.widthInTicks
				= windowFrames / m_clip->outputFramesPerTick();
			// refreshSpansClipMapping() re-derives the same window at the
			// scale captured above and applies the playback-faithful anchor
			// (max(offset, 0) ticks from the clip's left edge).
			refreshSpansClipMapping();
		}
	}

	// The thumbnail caches peaks taken from one particular buffer, so it has
	// to be rebuilt from exactly the buffer that `paintEvent` is about to
	// draw -- the frozen buffer when the toolbar is OFF, the stretched buffer
	// when the waveform is shown stretched, the original otherwise. It is
	// rebuilt here, after the mapping above has settled, so the thumbnail and
	// the plan can never disagree about the buffer: a mapping that switched
	// buffers inside the branch chain (e.g. a stale stretched buffer replaced
	// by the source) would otherwise leave a thumbnail full of peaks from the
	// buffer that no longer plays. Sharing `waveformBuffer()` keeps the two
	// in step.
	m_sampleThumbnail = SampleThumbnail{*waveformBuffer()};

	// set tooltip to filename so that user can see what sample this
	// sample-clip contains
	setToolTip(
		!m_clip->m_sample.sampleFile().isEmpty()
			? PathUtil::toAbsolute(m_clip->m_sample.sampleFile())
			: tr("Double-click to open sample")
	);
}


const Sample* SampleClipView::waveformBuffer() const
{
	// With the toolbar OFF and a frozen mapping, the waveform is drawn from
	// exactly the buffer it was drawn from when the mapping was captured.
	// The clip's pitch mode and the existence of a stretched buffer are
	// deliberately NOT consulted here: neither may change what is displayed
	// merely because it changed (STRETCH_CALL_PATH_AUDIT.md, flaw 3). A
	// previously generated stretched buffer may remain available for
	// playback, but its existence must not force the waveform to change.
	const TrackContainerView* tcv =
		m_trackView ? m_trackView->trackContainerView() : nullptr;
	const auto toolbarStretch = tcv && tcv->stretchMode();
	if (!toolbarStretch && m_displayMapping.valid)
	{
		return m_displayMapping.buffer;
	}

	// Toolbar ON (or the mapping is not captured yet): the spans-clip display
	// follows the buffer the clip actually plays -- the stretched buffer once
	// an explicitly requested stretch has landed, otherwise the source. This
	// branch is unreachable while the toolbar is OFF with a frozen mapping,
	// so pitch mode alone can never select the stretched buffer for display.
	if (m_clip->pitchMode() == SampleClip::PitchMode::Stretch)
	{
		if (const auto stretched = m_clip->stretchedSample())
		{
			return stretched.get();
		}
	}
	return &m_clip->m_sample;
}


double SampleClipView::playbackTicksPerDrawnFrame(const SampleClip& clip,
	const Sample& buffer)
{
	// The scale must match computePlaybackPlan()'s consumption of this exact
	// buffer, so the decision is keyed on buffer identity the way playback
	// keys it: a stretched buffer is read one frame per output frame, the
	// source is read at the pitch mode's speed.
	const auto stretched = clip.stretchedSample();
	if (stretched && &buffer == stretched.get())
	{
		return 1.0 / clip.outputFramesPerTick();
	}
	if (clip.pitchMode() == SampleClip::PitchMode::Resample)
	{
		return clip.outputFramesPerSourceFrame() / clip.outputFramesPerTick();
	}
	// Stretch mode drawing the source while a stretch result is still owed
	// or in flight: the preview must show the audio the way the finished
	// stretch will present it, i.e. at the ratio's speed -- the same scale
	// the stretched buffer will be drawn at once it commits (its frame index
	// is the output-frame coordinate). Falling through to the degraded
	// natural speed here is what made the drag preview revert to the
	// original audio's length and jump when the real buffer landed.
	if (clip.stretchPreviewPending())
	{
		return clip.outputFramesPerSourceFrame() / clip.outputFramesPerTick();
	}
	// Degraded Stretch (or any other mode reading the source): playback
	// plays the source at its natural speed, not the ratio's.
	const auto ratio = clip.stretchRatio();
	const auto naturalScale
		= clip.outputFramesPerSourceFrame() / (ratio > 0.0 ? ratio : 1.0);
	return naturalScale / clip.outputFramesPerTick();
}


SampleClipView::WaveformPlan SampleClipView::waveformGeometry(const SampleClip& clip,
	const Sample& buffer, double pxPerTick, bool stretchMode, double xOffset)
{
	WaveformPlan plan;
	plan.buffer = &buffer;

	const double size = buffer.sampleSize();
	if (size <= 0.0)
	{
		return plan;
	}

	// Width of the *whole* source in pixels at the source's natural speed.
	// Every pixel of that width is worth the same amount of source audio no
	// matter how long the clip is, which is what "the waveform keeps its
	// natural scale" means.
	const double naturalWidth = static_cast<double>(clip.sampleLength()) * pxPerTick;

	// Where source frame 0 sits: upstream draws the sample offset by the
	// clip's start-time offset, so a positive offset (leading silence) shifts
	// the waveform right and a left trim shifts it left.
	const double frameZeroX = static_cast<double>(clip.startTimeOffset()) * pxPerTick - xOffset;

	// The stretchMode parameter comes from waveformPlan() and reflects ONLY
	// the toolbar Stretch state. It must not be overridden by the clip's
	// pitch mode or stretch ratio. Audio processing and waveform rendering
	// are independent: the toolbar controls the drawing geometry, the pitch
	// mode controls the audio processing.
	const auto spansClip = stretchMode;

	if (!spansClip)
	{
		// Source-space drawing: the buffer being played is the original source,
		// drawn at its natural scale, so resizing the clip -- longer *or* shorter
		// -- can never change how many pixels one cycle of the waveform occupies.
		// Only the retained source range is drawn, so a trim visibly removes audio
		// instead of compressing it.
		// The clip's length is deliberately not consulted: deriving the drawn
		// range from it is what made a shortened clip draw a fraction of the
		// source across the full natural width, i.e. a waveform that visibly
		// slowed down as the clip was dragged shorter.
		const double first = std::clamp(static_cast<double>(clip.sourceStartFrame()), 0.0, size);
		const double last = std::clamp(static_cast<double>(clip.sourceEndFrame()), first, size);
		const double range = last - first;
		if (range <= 0.0)
		{
			plan.width = 0;
			return plan;
		}

		// The visible waveform is clipped at the clip's left edge, not pinned
		// to source frame 0. A left trim discards the beginning of the audio;
		// the retained portion must appear starting at the clip's left edge
		// with the same horizontal scale and phase, not shifted rightward
		// into the clip. The width tracks the retained range at the natural
		// scale, so the drawing never stretches or compresses.
		plan.sampleStart = static_cast<float>(first / size);
		plan.sampleEnd = static_cast<float>(last / size);
		plan.width = static_cast<float>(naturalWidth * (range / size));
		plan.x = static_cast<float>(frameZeroX);
		return plan;
	}

	// Whether the pitch-preserving buffer has landed yet or not, the clip's own
	// mapping reports the range that is audible inside this clip -- exactly
	// what the listener hears. computePlaybackPlan() clamps its read window to
	// the buffer's end, so output frames past the audible window play silence
	// no matter how long the clip is: the clip's length is not permission to
	// manufacture waveform content.
	//
	// While a stretch result is still owed or in flight (a drag between press
	// and release, or the one computation after it), the source is drawn with
	// the Preview mapping -- the source at the stretch ratio's speed -- which
	// is geometrically identical to the drawing the finished stretched buffer
	// will produce: its frame index is the output-frame coordinate, so its
	// drawn window is the same [startOutput, endOutput] range expressed as a
	// fraction of the same expected size. The preview therefore tracks every
	// mouse-move and the commit changes only peak detail, never geometry.
	// Without this the mapping would fall back to the degraded natural-speed
	// drawing and the preview would revert to the original audio's length
	// until the buffer landed, then jump.
	const auto stretched = clip.stretchedSample();
	const auto previewPending = clip.stretchPreviewPending()
		&& (!stretched || &buffer != stretched.get());
	const auto mapping = clip.waveformMapping(buffer,
		previewPending ? SampleClip::SourceMapping::Preview
					 : SampleClip::SourceMapping::Playback);
	plan.sampleStart = mapping.sampleStart;
	plan.sampleEnd = mapping.sampleEnd;

	// Toolbar on: the drawing agrees with playback. The audible window is
	// drawn at the speed playback consumes it (the same scale the ON -> OFF
	// freeze captures), anchored where the audio's first audible frame plays:
	// max(offset, 0) ticks from the clip's left edge. Clip regions beyond the
	// audio's end -- or before it, for a leading start-time offset -- stay
	// visibly empty instead of being filled with stretched audio. When the
	// audio does span the clip exactly, this is numerically identical to the
	// edge-to-edge drawing it replaces.
	const auto windowFrames
		= (static_cast<double>(mapping.sampleEnd) - static_cast<double>(mapping.sampleStart))
		* size;
	if (windowFrames <= 0.0)
	{
		plan.width = 0.0f;
		plan.x = static_cast<float>(-xOffset);
		return plan;
	}
	plan.width = static_cast<float>(windowFrames
		* playbackTicksPerDrawnFrame(clip, buffer) * pxPerTick);
	plan.x = static_cast<float>(
		std::max(0.0, static_cast<double>(clip.startTimeOffset())) * pxPerTick
		- xOffset);

	return plan;
}


SampleClipView::WaveformPlan SampleClipView::waveformPlan()
{
	const TrackContainerView* tcv =
		m_trackView ? m_trackView->trackContainerView() : nullptr;
	const auto toolbarStretch = tcv && tcv->stretchMode();

	// Toolbar OFF with a frozen mapping: draw exactly the frozen mapping,
	// rescaled only for zoom and scroll. The clip's live length, pitch
	// mode, stretch ratio and stretched buffer are deliberately not
	// consulted -- resizing the clip changes its boundary, never the
	// waveform's existing audio-to-display mapping.
	if (!toolbarStretch && m_displayMapping.valid) { return frozenPlan(); }

	return derivePlan();
}



SampleClipView::WaveformPlan SampleClipView::frozenPlan()
{
	WaveformPlan plan;
	const float ppb = fixedClips()
		? (parentWidget()->width() - 2 * BORDER_WIDTH) / (float) m_clip->length().getBar()
		: pixelsPerBar();
	const float nom = Engine::getSong()->getTimeSigModel().getNumerator();
	const float den = Engine::getSong()->getTimeSigModel().getDenominator();
	const float ticksPerBar = DefaultTicksPerBar * nom / den;

	plan.buffer = m_displayMapping.buffer;
	plan.sampleStart = m_displayMapping.sampleStart;
	plan.sampleEnd = m_displayMapping.sampleEnd;
	// The mapping is stored in ticks; waveformGeometry works in pixels per
	// tick, so rescale with ppb / ticksPerBar -- the same conversion
	// derivePlan() feeds waveformGeometry(). Zoom changes ppb and nothing
	// else; the mapping itself is never recomputed here.
	const float pxPerTick = ppb / ticksPerBar;
	plan.width = static_cast<float>(m_displayMapping.widthInTicks * pxPerTick);
	// xInTicks is relative to the clip's left edge at capture time. A
	// toolbar-off left trim keeps the audio's absolute timeline anchor
	// (startPosition + startTimeOffset) fixed by changing the start-time
	// offset, so the drawn left edge must move by the offset change since
	// capture: the waveform stays at its absolute timeline position while
	// the clip's edge (and the widget) moves. When the offset is unchanged
	// (right trims, whole-clip moves) this term is zero and the waveform
	// moves with the clip exactly as before.
	const auto offsetDelta = static_cast<double>(m_clip->startTimeOffset())
		- m_displayMapping.startTimeOffsetAtCapture;
	plan.x = static_cast<float>((m_displayMapping.xInTicks + offsetDelta)
		* pxPerTick - m_paintPixmapXPosition);
	return plan;
}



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



SampleClipView::WaveformPlan SampleClipView::derivePlan()
{
	const auto& original = m_clip->m_sample;
	if (original.sampleSize() <= 0)
	{
		WaveformPlan plan;
		plan.buffer = waveformBuffer();
		return plan;
	}

	const float ppb = fixedClips()
		? (parentWidget()->width() - 2 * BORDER_WIDTH) / (float) m_clip->length().getBar()
		: pixelsPerBar();
	const float nom = Engine::getSong()->getTimeSigModel().getNumerator();
	const float den = Engine::getSong()->getTimeSigModel().getDenominator();
	const float ticksPerBar = DefaultTicksPerBar * nom / den;

	// Waveform rendering obeys the toolbar Stretch state ONLY.
	// The toolbar Stretch button controls whether the waveform is drawn
	// stretched across the clip (ON) or at natural source scale (OFF).
	// Audio processing (pitch mode Stretch/Resample) is independent and
	// must not affect the waveform geometry.
	const TrackContainerView* tcv =
		m_trackView ? m_trackView->trackContainerView() : nullptr;
	const auto toolbarStretch = tcv && tcv->stretchMode();
	const auto pitchModeIsStretch = m_clip->pitchMode() == SampleClip::PitchMode::Stretch;
	const auto hasStretchedBuffer = pitchModeIsStretch && m_clip->stretchedSample() != nullptr;
	const auto pitchModeIsResample = m_clip->pitchMode() == SampleClip::PitchMode::Resample;
	const auto clipIsStretched = m_clip->isStretched();

	// Display state: the drawing is playback-faithful (spans-clip) whenever
	// the buffer it depicts is not consumed at its natural speed -- toolbar
	// Stretch ON, a stretched buffer, or Resample reading the source at the
	// ratio's speed. Only degraded Stretch (the source at its natural speed)
	// keeps the source-space branch. Deriving the initial mapping of a
	// Resample clip from source-space geometry is what made the right half
	// of a cut, previously stretched clip revert to its pre-stretch
	// appearance: the clip plays at the ratio's speed while its new view
	// drew the source at the natural scale.
	const auto spansClip = spansClipDrawing(toolbarStretch, *waveformBuffer());

	// Enhanced diagnostic logging with all three states
	StretchDebug::instance().logWaveformPlan(
		makeClipId(m_clip),
		static_cast<bool>(toolbarStretch),
		static_cast<bool>(pitchModeIsStretch),
		static_cast<bool>(hasStretchedBuffer),
		static_cast<bool>(pitchModeIsResample),
		static_cast<bool>(clipIsStretched),
		static_cast<bool>(spansClip),
		m_clip->stretchRatio());

	return waveformGeometry(*m_clip, *waveformBuffer(), ppb / ticksPerBar,
		spansClip, m_paintPixmapXPosition);
}



void SampleClipView::onEditModeChanged()
{
	const TrackContainerView* tcv =
		m_trackView ? m_trackView->trackContainerView() : nullptr;
	const auto toolbarStretch = tcv && tcv->stretchMode();

	if (toolbarStretch)
	{
		// OFF -> ON: the toolbar promises that resizing now stretches the
		// waveform, so the frozen mapping is discarded and the waveform is
		// recomputed to span the clip. This is the only toolbar transition
		// that re-derives the mapping.
		m_displayMapping = DisplayMapping{};
		m_displayMappingOwner.reset();
		updateSample();
		// Observational instrumentation: prove the toolbar state really
		// changed and that the mapping was re-derived (not frozen) on ON.
		StretchDebug::instance().logTrimFromStartView(makeClipId(m_clip),
			"toolbar toggled ON, mapping re-derived",
			reinterpret_cast<uintptr_t>(m_displayMapping.buffer),
			static_cast<int>(m_displayMapping.buffer
				? m_displayMapping.buffer->sampleSize() : 0),
			m_displayMapping.sampleStart, m_displayMapping.sampleEnd,
			m_displayMapping.widthInTicks, m_displayMapping.xInTicks, 0.0);
		return;
	}

	// ON -> OFF: the mode has already changed, so derivePlan() would now
	// produce the source-space mapping. Freeze the drawing that was on
	// screen immediately before the toggle instead: capture it from the
	// pre-toggle state (as if the toolbar were still ON). The capture is
	// playback-faithful (see captureDisplayMapping): the buffer playback
	// reads, the audible window at the speed playback consumes it, anchored
	// at the audio's absolute timeline position. No re-derivation from the
	// clip's length, no audio processing, no reset to the pre-stretch
	// source: toggling the toolbar OFF must not change the speed, position
	// or scale of existing waveform content, and regions without audio
	// must stay empty.
	//
	// updateSample() is called after the mapping is frozen so the cached
	// thumbnail is rebuilt from the frozen buffer. Without this the
	// thumbnail keeps showing the pre-toggle buffer and the drawn
	// waveform disagrees with the painted one -- the clip body renders
	// the stretched audio while the waveform inside it shows the
	// original, which is the regression the user reported.
	captureDisplayMapping(true);
	updateSample();

	// Observational instrumentation: record the frozen mapping the toggle
	// captured (with its pixels-per-source-frame ratio) so the log can prove
	// the ON -> OFF transition preserved the drawing byte-for-byte.
	if (m_displayMapping.valid && m_displayMapping.buffer)
	{
		const auto size = static_cast<double>(m_displayMapping.buffer->sampleSize());
		const auto frames = (m_displayMapping.sampleEnd - m_displayMapping.sampleStart) * size;
		StretchDebug::instance().logTrimFromStartView(makeClipId(m_clip),
			"toolbar toggled OFF, mapping frozen",
			reinterpret_cast<uintptr_t>(m_displayMapping.buffer),
			static_cast<int>(size), m_displayMapping.sampleStart,
			m_displayMapping.sampleEnd, m_displayMapping.widthInTicks,
			m_displayMapping.xInTicks, frames > 0.0 ? m_displayMapping.widthInTicks / frames : 0.0);
	}
}



void SampleClipView::captureDisplayMapping(bool preToggleStretch)
{
	// Capture the mapping that is on screen right now. Width and x are
	// stored in timeline ticks so that zooming (which legitimately changes
	// pixel geometry) rescales the frozen drawing proportionally without
	// re-deriving anything from the clip's live model state.
	//
	// preToggleStretch: the ON -> OFF toolbar transition calls this AFTER
	// the mode has already changed, so derivePlan() would produce the
	// source-space mapping. Passing true captures the drawing from the
	// pre-toggle state instead. The capture is playback-faithful, not
	// edge-to-edge: the drawn window is the clip's audible window in the
	// buffer playback actually reads (waveformMapping), the width is that
	// window's duration at the speed playback consumes it, and the anchor
	// is the audio's absolute timeline position. When the buffer fills the
	// clip exactly this is numerically identical to the toolbar-on
	// edge-to-edge drawing; when the clip has empty regions (the clip is
	// longer than the audible audio) the drawing keeps its playback speed
	// instead of being stretched to fill them -- toggling the toolbar OFF
	// must never change the speed, position or scale of existing content.
	WaveformPlan current;
	if (preToggleStretch)
	{
		const float ppb = fixedClips()
			? (parentWidget()->width() - 2 * BORDER_WIDTH) / (float) m_clip->length().getBar()
			: pixelsPerBar();
		const float nom = Engine::getSong()->getTimeSigModel().getNumerator();
		const float den = Engine::getSong()->getTimeSigModel().getDenominator();
		const float ticksPerBar = DefaultTicksPerBar * nom / den;
		const double pxPerTick = ppb / ticksPerBar;

		// The buffer playback reads right now: the stretched one once it is
		// valid, the source otherwise (degraded Stretch plays the source at
		// its natural speed, Resample at the ratio's speed -- the scale
		// decision belongs to waveformGeometry, which makes it by buffer
		// identity and pitch mode exactly as computePlaybackPlan does).
		const auto stretched = m_clip->stretchedSample();
		const Sample& drawn = stretched ? *stretched : m_clip->m_sample;

		// One implementation of the toolbar-ON drawing: the freeze captures
		// exactly what the ON state renders, so the two can never disagree
		// about the audible window, the playback scale or the anchor. This
		// path needs the geometry explicitly because derivePlan() below
		// would consult the toolbar, which has already switched OFF by the
		// time the transition handler runs.
		current = waveformGeometry(*m_clip, drawn, pxPerTick,
			/*stretchMode=*/true, m_paintPixmapXPosition);
	}
	else
	{
		current = derivePlan();
	}

	const float ppb = fixedClips()
		? (parentWidget()->width() - 2 * BORDER_WIDTH) / (float) m_clip->length().getBar()
		: pixelsPerBar();
	const float nom = Engine::getSong()->getTimeSigModel().getNumerator();
	const float den = Engine::getSong()->getTimeSigModel().getDenominator();
	const float ticksPerBar = DefaultTicksPerBar * nom / den;
	const double pxPerTick = ppb / ticksPerBar;

	m_displayMapping.buffer = current.buffer;
	m_displayMapping.sampleStart = current.sampleStart;
	m_displayMapping.sampleEnd = current.sampleEnd;
	m_displayMapping.widthInTicks = pxPerTick > 0.0 ? current.width / pxPerTick : 0.0;
	m_displayMapping.xInTicks = pxPerTick > 0.0 ? (current.x + m_paintPixmapXPosition) / pxPerTick : 0.0;
	m_displayMapping.startTimeOffsetAtCapture = m_clip->startTimeOffset();
	// Record the transformation actually captured, not merely how the
	// capture was requested: a non-pre-toggle capture goes through
	// derivePlan(), whose spans-clip decision now also covers a drawn
	// non-source buffer and Resample's ratio-speed consumption of the
	// source. Recording the same decision here keeps the frozen mapping's
	// kind in step with its scale, so a later toolbar-off edit reconciles it
	// with the matching refresh (refreshSpansClipMapping vs.
	// refreshSourceSpaceMapping) instead of re-deriving a ratio-speed
	// drawing from source-space geometry -- which would re-introduce the
	// pre-stretch appearance this capture just avoided.
	m_displayMapping.spansClipCapture = spansClipDrawing(preToggleStretch,
		*current.buffer);
	m_displayMapping.pitchModeAtCapture = static_cast<int>(m_clip->pitchMode());

	// A mapping is only valid when its source buffer actually holds audio.
	// Capturing while the sample is still being loaded (or has been replaced
	// by an empty one) would freeze an empty waveform permanently: the next
	// paint would draw nothing, and no subsequent edit would ever re-capture
	// because the mapping would already be "valid". Leave it invalid instead;
	// the next sampleChanged re-enters updateSample and captures from the
	// buffer that is now ready.
	const auto capturedSize = current.buffer ? current.buffer->sampleSize() : 0;
	m_displayMapping.valid = (capturedSize > 0);
	StretchDebug::instance().logMappingCapture(
		makeClipId(m_clip),
		reinterpret_cast<uintptr_t>(current.buffer),
		static_cast<int>(capturedSize),
		m_displayMapping.valid,
		preToggleStretch ? "pre-toggle freeze" : "updateSample capture");

	// Keep a mapped stretched buffer alive so the raw pointer can never
	// dangle even if the clip later replaces its stretched buffer. The
	// clip's own m_sample needs no owner: the view reaches it through
	// m_clip, which outlives the mapping. derivePlan() above resolved the
	// buffer through the very same stretchedSample() call, so when the drawn
	// buffer is not the clip's own sample this returns the same object.
	m_displayMappingOwner = current.buffer != &m_clip->m_sample
		? m_clip->stretchedSample()
		: nullptr;
	if (current.buffer != &m_clip->m_sample && !m_displayMappingOwner)
	{
		// Defensive: the drawn buffer came from somewhere else and we could
		// not take ownership of it. Invalidate rather than risk a dangling
		// pointer; the next paint re-derives the mapping.
		m_displayMapping = DisplayMapping{};
	}
}



void SampleClipView::refreshSourceSpaceMapping()
{
	// Toolbar OFF: a source-space edit (a trim or an extension) moved the
	// clip's boundary. The frozen mapping must follow the edit while keeping
	// the exact same audio-to-screen transformation: the same buffer, the
	// same pixels-per-source-frame, and the same audio at the same song-time
	// coordinates. Only the visible clipping interval may change.
	//
	// SampleThumbnail::visualize() maps the drawn source window linearly onto
	// the drawing rectangle, so the pixels-per-source-frame ratio is
	// width / (window size in frames). Keeping the old width while shrinking
	// the window would therefore RESCALE the drawing -- the bug this function
	// used to have. Instead the whole mapping is re-derived from the clip's
	// live source-space geometry (waveformGeometry's source-space branch),
	// which is exactly the transformation the toolbar-OFF drawing would use
	// without a frozen mapping: width = retained range at the natural scale,
	// x = the start-time offset's position of source frame 0. A right trim
	// changes only the drawn range (the drawing's right edge moves in); a
	// left trim changes only the offset (the drawing slides left with the
	// clip's edge); both keep the ratio constant.
	if (!m_displayMapping.valid || !m_displayMapping.buffer) { return; }
	const auto& buffer = *m_displayMapping.buffer;
	if (buffer.sampleSize() <= 0) { return; }

	const auto before = m_displayMapping;
	const auto beforeSize = static_cast<double>(buffer.sampleSize());
	const auto beforeFrames = (before.sampleEnd - before.sampleStart) * beforeSize;
	const auto beforeRatio = beforeFrames > 0.0 ? before.widthInTicks / beforeFrames : 0.0;

	const float ppb = fixedClips()
		? (parentWidget()->width() - 2 * BORDER_WIDTH) / (float) m_clip->length().getBar()
		: pixelsPerBar();
	const float nom = Engine::getSong()->getTimeSigModel().getNumerator();
	const float den = Engine::getSong()->getTimeSigModel().getDenominator();
	const float ticksPerBar = DefaultTicksPerBar * nom / den;
	const double pxPerTick = ppb / ticksPerBar;
	if (pxPerTick <= 0.0) { return; }

	// Re-derive the source-space drawing from the clip's live state, at the
	// frozen buffer and the current zoom. The buffer is passed explicitly so
	// the mapping can never silently switch buffers.
	const auto plan = waveformGeometry(*m_clip, buffer, pxPerTick,
		/*stretchMode=*/false, m_paintPixmapXPosition);

	m_displayMapping.sampleStart = plan.sampleStart;
	m_displayMapping.sampleEnd = plan.sampleEnd;
	m_displayMapping.widthInTicks = plan.width / pxPerTick;
	m_displayMapping.xInTicks = (plan.x + m_paintPixmapXPosition) / pxPerTick;
	// The re-derived xInTicks already encodes the current start-time offset
	// (waveformGeometry's source-space branch anchors the drawing at
	// offset * pxPerTick). Record the offset the mapping now corresponds
	// to, so frozenPlan()'s offset-delta compensation contributes exactly
	// zero for this mapping and the drawing stays byte-for-byte identical.
	m_displayMapping.startTimeOffsetAtCapture = m_clip->startTimeOffset();
	// The mapping now reflects the clip's current pitch mode as well.
	m_displayMapping.pitchModeAtCapture = static_cast<int>(m_clip->pitchMode());

	const auto afterSize = static_cast<double>(buffer.sampleSize());
	const auto afterFrames = (m_displayMapping.sampleEnd - m_displayMapping.sampleStart) * afterSize;
	const auto afterRatio = afterFrames > 0.0 ? m_displayMapping.widthInTicks / afterFrames : 0.0;
	StretchDebug::instance().logTrimFromStartView(makeClipId(m_clip),
		"source-space edit applied", reinterpret_cast<uintptr_t>(&buffer),
		static_cast<int>(afterSize), m_displayMapping.sampleStart,
		m_displayMapping.sampleEnd, m_displayMapping.widthInTicks,
		m_displayMapping.xInTicks, afterRatio);
	StretchDebug::instance().logTrimFromStartView(makeClipId(m_clip),
		"previous frozen mapping", reinterpret_cast<uintptr_t>(&buffer),
		static_cast<int>(beforeSize), before.sampleStart, before.sampleEnd,
		before.widthInTicks, before.xInTicks, beforeRatio);
}



void SampleClipView::refreshSpansClipMapping()
{
	// Toolbar OFF: a trim moved the clip's boundary. The frozen spans-clip
	// mapping follows the edit at the FROZEN scale: the drawn window is
	// the clip's current audible range in the frozen buffer's coordinates
	// (the same mapping playback uses -- for the stretched buffer, frame
	// index = output frame; for the source buffer, sourceFrameAtOutputFrame),
	// and the drawn width is that window measured in the frozen
	// pixels-per-frame scale. This is what makes revealing and
	// over-extending behave correctly and differently:
	// - Revealing (the window grows over source frames the drawing no
	//   longer showed): the width grows proportionally, so the recovered
	//   audio appears at its correct source-time position and the existing
	//   content keeps its exact time relationship.
	// - Over-extending into empty space (the window clamps at the buffer's
	//   end): the width stops growing with the clip, so the extra clip
	//   width stays empty instead of the drawing being stretched or slowed
	//   down to fill it. Revealing more source audio is never the same
	//   transformation as stretching existing content.
	const auto buffer = m_displayMapping.buffer;
	if (!buffer || buffer->sampleSize() <= 0) { return; }

	const auto before = m_displayMapping;
	const auto size = static_cast<double>(buffer->sampleSize());
	const auto beforeFrames = (before.sampleEnd - before.sampleStart) * size;
	const auto frozenScale = beforeFrames > 0.0
		? before.widthInTicks / beforeFrames : 0.0;
	if (frozenScale <= 0.0)
	{
		// A degenerate capture carries no usable scale; re-derive the
		// spans-clip mapping from the clip's live state instead.
		captureDisplayMapping(true);
		return;
	}

	const auto mapping = m_clip->waveformMapping(*buffer);
	const auto windowFrames
		= (static_cast<double>(mapping.sampleEnd) - static_cast<double>(mapping.sampleStart)) * size;
	if (windowFrames <= 0.0) { return; }

	m_displayMapping.sampleStart = mapping.sampleStart;
	m_displayMapping.sampleEnd = mapping.sampleEnd;
	m_displayMapping.widthInTicks = windowFrames * frozenScale;
	// Playback-faithful anchor. Output frame f plays at absolute timeline
	// tick startPosition + startTimeOffset + f / oft, and the window's first
	// frame is max(0, -offset) * oft (the audible start for a positive
	// offset, the clip's left edge otherwise). That frame therefore plays at
	// startPosition + max(offset, 0), so the drawing must start
	// max(offset, 0) ticks from the clip's left edge: a positive offset has
	// leading silence before the audio, a negative offset starts the audio at
	// the edge (the audio before the edge plays outside the clip's visual
	// span and is not drawn). With this anchor the drawn content keeps its
	// exact absolute timeline position under any trim, because a left trim
	// keeps length - offset (and therefore the window end) invariant while
	// the window start tracks the edge's output frame.
	m_displayMapping.xInTicks
		= std::max(0.0, static_cast<double>(m_clip->startTimeOffset()));
	// The anchor already encodes the current offset, so the offset-delta
	// compensation in frozenPlan() must contribute zero from now on: record
	// the offset the mapping now corresponds to.
	m_displayMapping.startTimeOffsetAtCapture = m_clip->startTimeOffset();
	// The scale kept here is the one derived for (or preserved through) the
	// clip's current pitch mode; record it so a later mode transition is
	// detected as a stale scale rather than preserved again.
	m_displayMapping.pitchModeAtCapture = static_cast<int>(m_clip->pitchMode());

	const auto afterRatio = m_displayMapping.widthInTicks / windowFrames;
	StretchDebug::instance().logTrimFromStartView(makeClipId(m_clip),
		"spans-clip edit applied", reinterpret_cast<uintptr_t>(buffer),
		static_cast<int>(size), m_displayMapping.sampleStart,
		m_displayMapping.sampleEnd, m_displayMapping.widthInTicks,
		m_displayMapping.xInTicks, afterRatio);
	StretchDebug::instance().logTrimFromStartView(makeClipId(m_clip),
		"previous frozen mapping", reinterpret_cast<uintptr_t>(buffer),
		static_cast<int>(size), before.sampleStart, before.sampleEnd,
		before.widthInTicks, before.xInTicks, frozenScale);
}


void SampleClipView::logRenderedWaveform(const WaveformPlan& plan, const char* reason)
{
	const float ppb = fixedClips()
		? (parentWidget()->width() - 2 * BORDER_WIDTH) / (float) m_clip->length().getBar()
		: pixelsPerBar();
	StretchDebug::instance().logWaveformRendered(
		makeClipId(m_clip),
		reinterpret_cast<uintptr_t>(plan.buffer),
		plan.buffer ? static_cast<int>(plan.buffer->sampleSize()) : 0,
		plan.x, plan.width, plan.sampleStart, plan.sampleEnd,
		std::string(reason) + " ppb=" + std::to_string(ppb));
}


void SampleClipView::constructContextMenu(QMenu* cm)
{
	cm->addSeparator();


	QAction* recordToggleAction = cm->addAction(embed::getIconPixmap("record"),
                          tr("Set/clear record"),
                          m_clip, &SampleClip::toggleRecord);
	
	recordToggleAction->setEnabled(recordingCapabilitiesAvailable());

	cm->addAction(
		embed::getIconPixmap("flip_x"),
		tr("Reverse sample"),
		this,
		SLOT(reverseSample())
	);

	cm->addAction(
		embed::getIconPixmap("automation_ghost_note"),
		tr("Set as ghost in automation editor"),
		this,
		SLOT(setAutomationGhost())
	);

	// Pitch mode: Resample (traditional speed+pitch change) vs Stretch
	// (real time-stretch preserving pitch). Mutually exclusive; selecting
	// the already-active mode is a no-op. The mode switch never changes
	// the clip's length. Stretch is always offered when the build has a
	// pitch-preserving algorithm.
	//
	// Selecting Stretch here also arms the toolbar's Stretch edit mode:
	// edge drags only stretch when that mode is active (ClipView classifies
	// the drag as a stretch solely from the toolbar state), so without this
	// the menu selection alone would leave the user trimming on the next
	// drag. Selecting Resample leaves the toolbar as it is -- stretching
	// the clip's length while rendering resampled audio is a valid
	// combination.
	const auto pitchMenu = cm->addMenu(tr("Pitch mode"));
	const auto resampleAction = pitchMenu->addAction(tr("Resample"));
	resampleAction->setCheckable(true);
	resampleAction->setChecked(m_clip->pitchMode() == SampleClip::PitchMode::Resample);
	const auto stretchAction = pitchMenu->addAction(tr("Stretch"));
	stretchAction->setCheckable(true);
	stretchAction->setChecked(m_clip->pitchMode() == SampleClip::PitchMode::Stretch);
	const auto setMode = [this](SampleClip::PitchMode mode)
	{
		if (m_clip->pitchMode() == mode) { return; }
		m_clip->getTrack()->addJournalCheckPoint();
		m_clip->setJournalling(false);
		m_clip->setPitchMode(mode);
		m_clip->setJournalling(true);
		Engine::getSong()->setModified();
		if (mode == SampleClip::PitchMode::Stretch)
		{
			if (auto* songEditor = getGUI() ? getGUI()->songEditor() : nullptr)
			{
				songEditor->m_editor->setEditMode(SongEditor::EditMode::Stretch);
				songEditor->syncEditMode();
			}
		}
	};

	connect(resampleAction, &QAction::triggered, this, [this, setMode] { setMode(SampleClip::PitchMode::Resample); });
	connect(stretchAction, &QAction::triggered, this, [this, setMode] { setMode(SampleClip::PitchMode::Stretch); });

#ifdef LMMS_HAVE_SOUNDTOUCH
	stretchAction->setEnabled(true);
	stretchAction->setToolTip(tr("Real time-stretch preserving pitch"));
#else
	// Built without SoundTouch, so there is no pitch-preserving algorithm to
	// offer; a clip saved in Stretch mode still plays, just resampled.
	stretchAction->setEnabled(false);
	stretchAction->setToolTip(tr("Stretch requires LMMS to be built with SoundTouch"));
#endif

}




void SampleClipView::dragEnterEvent( QDragEnterEvent * _dee )
{
	if( StringPairDrag::processDragEnterEvent( _dee,
					{"samplefile", "sampledata"} ) == false )
	{
		ClipView::dragEnterEvent( _dee );
	}
}






void SampleClipView::dropEvent( QDropEvent * _de )
{
	if( StringPairDrag::decodeKey( _de ) == "samplefile" )
	{
		m_clip->setSampleFile( StringPairDrag::decodeValue( _de ) );
		_de->accept();
	}
	else if( StringPairDrag::decodeKey( _de ) == "sampledata" )
	{
		m_clip->setSampleBuffer(SampleBuffer::fromBase64(StringPairDrag::decodeValue(_de)));
		m_clip->updateLength();
		update();
		_de->accept();
	}
	else
	{
		ClipView::dropEvent( _de );
	}
}




void SampleClipView::mousePressEvent( QMouseEvent * _me )
{
	if( _me->button() == Qt::LeftButton &&
		_me->modifiers() & Qt::ControlModifier &&
		_me->modifiers() & Qt::ShiftModifier )
	{
		m_clip->toggleRecord();
	}
	else
	{
		if( _me->button() == Qt::MiddleButton && _me->modifiers() == Qt::ControlModifier )
		{
			auto sClip = dynamic_cast<SampleClip*>(getClip());
			if( sClip )
			{
				sClip->updateTrackClips();
			}
		}
		ClipView::mousePressEvent( _me );
	}
}




void SampleClipView::mouseReleaseEvent(QMouseEvent *_me)
{
	if( _me->button() == Qt::MiddleButton && !_me->modifiers() )
	{
		auto sClip = dynamic_cast<SampleClip*>(getClip());
		if( sClip )
		{
			sClip->playbackPositionChanged();
		}
	}
	ClipView::mouseReleaseEvent( _me );
}




void SampleClipView::mouseDoubleClickEvent( QMouseEvent * )
{
	if (m_trackView->trackContainerView()->knifeMode()) { return; }

	const QString selectedAudioFile = FileDialog::openAudioFile();

	if (selectedAudioFile.isEmpty()) { return; }
	
	if (!m_clip->hasSampleFileLoaded(selectedAudioFile))
	{
		auto sampleBuffer = SampleBuffer::fromFile(selectedAudioFile);
		if (sampleBuffer != SampleBuffer::emptyBuffer())
		{
			m_clip->setSampleBuffer(sampleBuffer);
		}
	}
	m_clip->updateLength();
}




void SampleClipView::paintEvent( QPaintEvent * pe )
{
	QPainter painter( this );

	if( !needsUpdate() )
	{
		painter.drawPixmap(m_paintPixmapXPosition, 0, m_paintPixmap);
		return;
	}

	setNeedsUpdate( false );

	const auto trackViewWidth = getTrackView()->rect().width();

	// Use the clip's height to avoid artifacts when rendering while something else is overlaying the clip.
	const auto viewPortRect = QRect(0, 0, trackViewWidth * 2, rect().height());

	m_paintPixmapXPosition = std::max(0, pe->rect().x() - trackViewWidth);

	if (m_paintPixmap.isNull() || m_paintPixmap.size() != viewPortRect.size())
	{
		m_paintPixmap = QPixmap(viewPortRect.size());
	}

	QPainter p( &m_paintPixmap );

	bool muted = m_clip->getTrack()->isMuted() || m_clip->isMuted();
	bool selected = isSelected();

	QLinearGradient lingrad(0, 0, 0, height());
	QColor c = painter.background().color();
	if (muted) { c = c.darker(150); }
	if (selected) { c = c.darker(150); }

	lingrad.setColorAt( 1, c.darker( 300 ) );
	lingrad.setColorAt( 0, c );

	// paint a black rectangle under the clip to prevent glitches with transparent backgrounds
	p.fillRect( rect(), QColor( 0, 0, 0 ) );

	if( gradient() )
	{
		p.fillRect( rect(), lingrad );
	}
	else
	{
		p.fillRect( rect(), c );
	}

	auto clipColor = m_clip->color().value_or(m_clip->getTrack()->color().value_or(painter.pen().brush().color()));

	p.setPen(clipColor);

	if (muted)
	{
		QColor penColor = p.pen().brush().color();
		penColor.setHsv(penColor.hsvHue(), penColor.hsvSaturation() / 4, penColor.value());
		p.setPen(penColor.darker(250));
	}
	if (selected)
	{
		p.setPen(p.pen().brush().color().darker(150));
	}

	const float spacing = BORDER_WIDTH + 1;

	const WaveformPlan plan = waveformPlan();

	// Observational instrumentation: record the geometry that is actually
	// being drawn. This call must never mutate the plan or the view state.
	const TrackContainerView* tcv =
		m_trackView ? m_trackView->trackContainerView() : nullptr;
	const auto toolbarStretch = tcv && tcv->stretchMode();
	logRenderedWaveform(plan,
		toolbarStretch ? "spans clip (toolbar on)"
		: m_displayMapping.valid ? "frozen (toolbar off)"
		: "source space");

	if (plan.buffer->sampleSize() > 0)
	{
		const auto param = SampleThumbnail::VisualizeParameters{
			.sampleRect = QRect(static_cast<int>(plan.x), spacing, static_cast<int>(plan.width), height() - spacing),
			.viewportRect = viewPortRect,
			.amplification = plan.buffer->amplification(),
			.sampleStart = plan.sampleStart,
			.sampleEnd = plan.sampleEnd,
			.reversed = plan.buffer->reversed()
		};

		m_sampleThumbnail.visualize(param, p);
	}

	QString name = PathUtil::cleanName(m_clip->m_sample.sampleFile());
	paintTextLabel(name, p);

	// disable antialiasing for borders, since its not needed
	p.setRenderHint( QPainter::Antialiasing, false );

	// inner border
	p.setPen( c.lighter( 135 ) );
	p.drawRect(
		-m_paintPixmapXPosition + 1,
		1,
		rect().right() - BORDER_WIDTH,
		rect().bottom() - BORDER_WIDTH );

	// outer border
	p.setPen( c.darker( 200 ) );
	p.drawRect(-m_paintPixmapXPosition, 0, rect().right(), rect().bottom());

	// draw the 'muted' pixmap only if the clip was manually muted
	if( m_clip->isMuted() )
	{
		const int spacing = BORDER_WIDTH;
		const int size = 14;
		p.drawPixmap( spacing, height() - ( size + spacing ),
			embed::getIconPixmap( "muted", size, size ) );
	}

	if ( m_marker )
	{
		p.setPen(markerColor());
		p.drawLine(m_markerPos, rect().bottom(), m_markerPos, rect().top());
	}
	// recording sample tracks is not possible at the moment

	if (m_clip->isRecord())
	{
		p.setFont(adjustedToPixelSize(p.font(), 10));

		const auto fontHeight = p.fontMetrics().height();

		const auto baseLine = height() - 3;

		constexpr int recordSymbolRadius = 3;
		constexpr int recordSymbolCenterX = recordSymbolRadius + 4;
		const int recordSymbolCenterY = baseLine - fontHeight / 2 + 1;

		constexpr int textStartX = recordSymbolCenterX + recordSymbolRadius + 4;

		auto textPos = QPoint(textStartX, baseLine);

		const auto rec = tr("Rec");

		p.setPen(textShadowColor());
		p.drawText(textPos + QPoint(1, 1), rec);

		p.setPen(textColor());
		p.drawText(textPos, rec);

		p.setBrush(QBrush(textColor()));

		p.drawEllipse(QPoint(recordSymbolCenterX, recordSymbolCenterY), recordSymbolRadius, recordSymbolRadius);
	}

	p.end();

	painter.drawPixmap(m_paintPixmapXPosition, 0, m_paintPixmap);
}




void SampleClipView::reverseSample()
{
	m_clip->m_sample.setReversed(!m_clip->m_sample.reversed());
	m_clip->setStartTimeOffset(m_clip->length() - m_clip->startTimeOffset() - m_clip->sampleLength());
	Engine::getSong()->setModified();
	update();
}



void SampleClipView::setAutomationGhost()
{
	auto aEditor = gui::getGUI()->automationEditor();
	aEditor->setGhostSample(m_clip);
	aEditor->parentWidget()->show();
	aEditor->show();
	aEditor->setFocus();
}
bool SampleClipView::recordingCapabilitiesAvailable() const
{
	return Engine::audioEngine()->captureDeviceAvailable();
}

} // namespace lmms::gui
