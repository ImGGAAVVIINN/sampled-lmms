/*
 * SampleClip.cpp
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
 
#include "SampleClip.h"
#include "StretchDebug.h"

#include <QDomElement>
#include <QFileInfo>

#include "PatternStore.h"
#include "PathUtil.h"
#include "SampleClipView.h"
#include "SampleStretch.h"
#include "SampleTrack.h"
#include "Song.h"

namespace lmms
{

SampleClip::SampleClip(Track* _track, Sample sample, bool isPlaying):
	Clip(_track),
	m_sample(std::move(sample)),
	m_isPlaying(false),
	m_startFrameOffset(0)
{
	// Before anything that could request stretch work: setSampleFile() below
	// already refreshes the stretch buffer.
	setupStretchDelivery();

	saveJournallingState( false );
	setSampleFile( "" );
	restoreJournallingState();

	// we need to receive bpm-change-events, because then we have to
	// change length of this Clip
	connect(Engine::getSong(), &Song::tempoChanged, this, &SampleClip::tempoChanged, Qt::DirectConnection);
	connect(Engine::getSong(), &Song::timeSignatureChanged, this, &SampleClip::updateLength);

	//playbutton clicked or space key / on Export Song set isPlaying to false
	connect( Engine::getSong(), SIGNAL(playbackStateChanged()),
			this, SLOT(playbackPositionChanged()), Qt::DirectConnection );
	//care about loops and jumps
	connect(Engine::getSong(), &Song::playbackPositionJumped,
			this, &SampleClip::playbackPositionChanged, Qt::DirectConnection);
	//care about mute Clips
	connect( this, SIGNAL(dataChanged()), this, SLOT(playbackPositionChanged()));
	//care about mute track
	connect( getTrack()->getMutedModel(), SIGNAL(dataChanged()),
			this, SLOT(playbackPositionChanged()), Qt::DirectConnection );
	//care about Clip position
	connect( this, SIGNAL(positionChanged()), this, SLOT(updateTrackClips()));

	setupStretchDelivery();
	updateTrackClips();
}

SampleClip::SampleClip(Track* track)
	: SampleClip(track, Sample(), false)
{
}

SampleClip::SampleClip(const SampleClip& orig) :
	Clip(orig),
	m_sample(std::move(orig.m_sample)),
	m_isPlaying(orig.m_isPlaying),
	m_startFrameOffset(orig.m_startFrameOffset),
	m_pitchMode(orig.m_pitchMode),
	m_sourceStartFrame(orig.m_sourceStartFrame),
	m_sourceEndFrame(orig.m_sourceEndFrame),
	m_stretchRatio(orig.m_stretchRatio)
{
	// The stretched buffer itself is deliberately not copied: it belongs to the
	// original clip's request. The clone asks for its own (setSampleFile below
	// refreshes it); until that arrives the clone plays the degraded-but
	// pitch-correct source path.
	setupStretchDelivery();
	saveJournallingState( false );
	setSampleFile( "" );
	restoreJournallingState();

	// we need to receive bpm-change-events, because then we have to
	// change length of this Clip
	connect(Engine::getSong(), &Song::tempoChanged, this, &SampleClip::tempoChanged, Qt::DirectConnection);
	connect( Engine::getSong(), SIGNAL(timeSignatureChanged(int,int)),
					this, SLOT(updateLength()));

	//playbutton clicked or space key / on Export Song set isPlaying to false
	connect( Engine::getSong(), SIGNAL(playbackStateChanged()),
			this, SLOT(playbackPositionChanged()), Qt::DirectConnection );
	//care about loops and jumps
	connect(Engine::getSong(), &Song::playbackPositionJumped,
			this, &SampleClip::playbackPositionChanged, Qt::DirectConnection);
	//care about mute Clips
	connect( this, SIGNAL(dataChanged()), this, SLOT(playbackPositionChanged()));
	//care about mute track
	connect( getTrack()->getMutedModel(), SIGNAL(dataChanged()),
			this, SLOT(playbackPositionChanged()), Qt::DirectConnection );
	//care about Clip position
	connect( this, SIGNAL(positionChanged()), this, SLOT(updateTrackClips()));

	updateTrackClips();
}




SampleClip::~SampleClip()
{
	auto sampletrack = dynamic_cast<SampleTrack*>(getTrack());
	if ( sampletrack )
	{
		sampletrack->updateClips();
	}
}




void SampleClip::changeLength( const TimePos & _length )
{
	// A bare length change never changes the playback speed: the ratio is
	// explicit stored state, not derived from the length. The playback plan
	// clamps source consumption at the clip's right edge, so this behaves as
	// an ordinary speed-preserving trim/extend. Editing operations that *do*
	// restretch go through stretchToLength / stretchFromStart instead.
	Clip::changeLength(std::max(static_cast<int>(_length), 1));
}



const QString& SampleClip::sampleFile() const
{
	return m_sample.sampleFile();
}

bool SampleClip::hasSampleFileLoaded(const QString & filename) const
{
	return m_sample.sampleFile() == filename;
}

void SampleClip::setSampleBuffer(std::shared_ptr<const SampleBuffer> sb)
{
	{
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		m_sample = Sample(std::move(sb));
	}
	// A brand-new source: everything of it is playable and nothing of it is
	// stretched yet. Any previous trim or stretch referred to the old buffer.
	m_sourceStartFrame = 0;
	m_sourceEndFrame = 0;
	m_stretchRatio = 1.0;
	updateLength();

	emit sampleChanged();

	Engine::getSong()->setModified();
	refreshStretchBuffer();
}

void SampleClip::setSampleFile(const QString& sf)
{
	// Remove any prior offset in the clip
	setStartTimeOffset(0);
	if (!sf.isEmpty())
	{
		m_sample = Sample(SampleBuffer::fromFile(sf));
		// Brand-new source: reset the explicit editing state (see above).
		m_sourceStartFrame = 0;
		m_sourceEndFrame = 0;
		m_stretchRatio = 1.0;
		updateLength();
	}
	else
	{
		// If there is no sample, make the clip a bar long
		float nom = Engine::getSong()->getTimeSigModel().getNumerator();
		float den = Engine::getSong()->getTimeSigModel().getDenominator();
		changeLength(DefaultTicksPerBar * (nom / den));
	}

	emit sampleChanged();
	emit playbackPositionChanged();
	refreshStretchBuffer();
}




void SampleClip::toggleRecord()
{
	m_recordModel.setValue( !m_recordModel.value() );
	emit dataChanged();
}




void SampleClip::playbackPositionChanged()
{
	Engine::audioEngine()->removePlayHandlesOfTypes( getTrack(), PlayHandle::Type::SamplePlayHandle );
	auto st = dynamic_cast<SampleTrack*>(getTrack());
	st->setPlayingClips( false );
}




void SampleClip::updateTrackClips()
{
	auto sampletrack = dynamic_cast<SampleTrack*>(getTrack());
	if( sampletrack)
	{
		sampletrack->updateClips();
	}
}




bool SampleClip::isPlaying() const
{
	return m_isPlaying;
}




void SampleClip::setIsPlaying(bool isPlaying)
{
	m_isPlaying = isPlaying;
}




void SampleClip::updateLength()
{
	// If the clip has already been manually resized, don't automatically resize it.
	if (getAutoResize())
	{
		if (getTrack()->trackContainer() == Engine::patternStore())
		{
			changeLength(TimePos::ticksPerBar() * Engine::patternStore()->lengthOfPattern(getTrack()->getClipNum(this)));
			return;
		}
		changeLength(sampleLength());
		setStartTimeOffset(0);
	}

	emit sampleChanged();
}


void SampleClip::tempoChanged()
{
	Clip::setStartTimeOffset(std::round(1.0f * m_startFrameOffset / Engine::framesPerTick()));
	updateLength();
	emit sampleChanged();
}

void SampleClip::setStartTimeOffset(const TimePos& startTimeOffset)
{
	m_startFrameOffset = startTimeOffset * Engine::framesPerTick();
	Clip::setStartTimeOffset(startTimeOffset);
}


TimePos SampleClip::sampleLength() const
{
	return static_cast<int>(m_sample.sampleSize() / Engine::framesPerTick(m_sample.sampleRate()));
}




void SampleClip::setSampleStartFrame(f_cnt_t startFrame)
{
	m_sample.setStartFrame(startFrame);
}




void SampleClip::setSamplePlayLength(f_cnt_t length)
{
	m_sample.setEndFrame(length);
}

uint64_t SampleClip::currentStretchKey() const
{
	// Key of the stretched buffer the clip's *current* parameters call for,
	// or 0 when no stretching applies (Resample mode, ratio 1.0, reversed
	// sample, or no sample at all).
	if (m_pitchMode != PitchMode::Stretch || !isStretched() || m_sample.reversed())
	{
		return 0;
	}
	const auto buffer = m_sample.buffer();
	if (!buffer || buffer->empty()) { return 0; }

	return SampleStretch::cacheKey(
		buffer.get(),
		sourceStartFrame(),
		sourceEndFrame(),
		buffer->sampleRate(),
		Engine::audioEngine()->outputSampleRate(),
		m_stretchRatio);
}
auto SampleClip::waveformMapping(const Sample& sampleToDraw,
	SourceMapping sourceMapping) const -> WaveformMapping
{
	const auto size = static_cast<double>(sampleToDraw.sampleSize());
	if (size <= 0.0) { return {}; }

	// Output-frame coordinates of the audible range, measured from the clip's
	// audible start. This is the same coordinate system playback uses, so the
	// range the waveform draws is the range the audio thread reads.
	const auto oft = outputFramesPerTick();
	const auto leading = std::max(0, -static_cast<int>(startTimeOffset()));
	const auto startOutput = static_cast<double>(leading) * oft;
	const auto endOutput = std::max(startOutput,
		(static_cast<double>(length()) - static_cast<double>(startTimeOffset())) * oft);

	// When drawing the stretched buffer itself, its frame index *is* the
	// output-frame coordinate by construction, so the mapping is a plain
	// fraction of its size. When drawing the original source, convert output
	// frames to source frames using the same mapping playback uses
	// (computePlaybackPlan):
	// - Resample mode: the source is consumed at ratio speed, so the
	//   conversion applies the ratio (sourceFrameAtOutputFrame).
	// - Stretch mode without a valid stretched buffer (the degraded
	//   fallback): playback plays the source at its NATURAL speed
	//   (naturalScale = outputFramesPerSourceFrame() / ratio, resampleRatio
	//   1.0) rather than filling the clip's duration. The waveform must
	//   represent exactly that path -- mapping the source at ratio speed
	//   here would draw a transformation nothing plays, and every re-anchor
	//   of the drawing (e.g. a left-edge trim) would then move the waveform
	//   away from the audio.
	const auto isStretchedBuffer = (m_pitchMode == PitchMode::Stretch
		&& hasStretchedSample()
		&& &sampleToDraw == stretchedSample().get());

	// Both source-buffer conversions below are clamped to the retained
	// source range exactly as computePlaybackPlan clamps them: playback
	// never reads outside [sourceStartFrame(), sourceEndFrame()], so the
	// waveform must never draw outside it either (a right trim narrows the
	// drawn window instead of showing audio past the retained range, and an
	// over-extended clip leaves the extra width empty).
	const auto srcStart = static_cast<double>(sourceStartFrame());
	const auto srcEnd = static_cast<double>(std::max(sourceStartFrame(), sourceEndFrame()));

	const auto toSourceFrame = [this, isStretchedBuffer, srcStart, srcEnd,
		sourceMapping](double outputFrame)
	{
		if (isStretchedBuffer)
		{
			return outputFrame; // stretched buffer frame index = output frame
		}
		auto sourceFrame = 0.0;
		if (m_pitchMode == PitchMode::Stretch && sourceMapping == SourceMapping::Playback)
		{
			// Degraded Stretch playback: natural speed. Divide the ratio
			// out of outputFramesPerSourceFrame() exactly as
			// computePlaybackPlan does with naturalScale.
			const auto ratio = m_stretchRatio > 0.0 ? m_stretchRatio : 1.0;
			const auto naturalScale = outputFramesPerSourceFrame() / ratio;
			sourceFrame = naturalScale > 0.0
				? static_cast<double>(sourceStartFrame()) + outputFrame / naturalScale
				: static_cast<double>(sourceStartFrame());
		}
		else
		{
			// Ratio speed: the same conversion playback uses in Resample
			// mode, and the transformation the finished stretched buffer
			// realizes (SourceMapping::Preview). The clamp below keeps the
			// drawn window inside the retained source range either way.
			sourceFrame = sourceFrameAtOutputFrame(outputFrame);
		}
		return std::clamp(sourceFrame, srcStart, srcEnd);
	};

	const auto sampleStart = static_cast<float>(std::clamp(toSourceFrame(startOutput) / size, 0.0, 1.0));
	const auto sampleEnd = static_cast<float>(std::clamp(toSourceFrame(endOutput) / size,
		static_cast<double>(sampleStart), 1.0));
	return {sampleStart, sampleEnd};
}

auto SampleClip::sourceEndFrame() const -> int
{
	const auto size = static_cast<int>(m_sample.sampleSize());
	if (m_sourceEndFrame <= 0 || m_sourceEndFrame > size) { return size; } // 0 == whole buffer
	return std::max(m_sourceStartFrame, m_sourceEndFrame);
}

auto SampleClip::sourceRangeTicks() const -> double
{
	const auto spt = sourceFramesPerTick();
	if (spt <= 0.0) { return 0.0; }
	return static_cast<double>(sourceEndFrame() - sourceStartFrame()) / spt;
}

auto SampleClip::stretchUnavailable() const -> bool
{
	// Stretch mode with a real stretch to perform, but no pitch-preserving
	// result available *yet*: the result is still being computed off-thread,
	// this build lacks SoundTouch entirely, or the processor failed on these
	// inputs. Playback then plays the source at its original speed (pitch
	// preserved, duration not filled) rather than silently resampling -- see
	// computePlaybackPlan. Once the result lands this returns false again.
	return m_pitchMode == PitchMode::Stretch && isStretched()
		&& !m_sample.reversed() && stretchedSample() == nullptr;
}

void SampleClip::setupStretchDelivery()
{
	// The receiver is a child of the clip, so it dies with the clip and the
	// manager cancels anything still outstanding for it at that point.
	m_stretchResult = new SampleStretchResult(this);
	connect(m_stretchResult, &SampleStretchResult::ready,
		this, &SampleClip::applyStretchResult);
}
void SampleClip::refreshStretchBuffer()
{
	const auto clipId = makeClipId(this);
	const auto buffer = m_sample.buffer();

	StretchDebug::instance().logRefreshStretchBuffer(
		clipId,
		static_cast<int>(m_pitchMode),
		m_stretchRatio,
		sourceStartFrame(),
		sourceEndFrame(),
		buffer && !buffer->empty());

	// Never compute here: see the header. This decides *what* the current
	// parameters call for, then either drops a stale cached buffer
	// synchronously or hands the work to the manager's worker thread.
	const auto clearStretched = [this, clipId]()
	{
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		const auto locker = QMutexLocker{&m_stretchMutex};
		m_stretchedSample.reset();
		m_stretchCacheKey = 0;
		StretchDebug::instance().logBufferStateChange(clipId, "cleared stretched buffer");
	};

	if (m_pitchMode != PitchMode::Stretch || !isStretched() || m_sample.reversed())
	{
		// Resample mode, ratio == 1.0, or a reversed sample: no stretched
		// buffer applies; the original playback path is used unchanged.
		// Invalidate any in-flight request too, so a result that is already
		// being computed cannot land after this point and be committed.
		++m_stretchGeneration;
		m_stretchAwaitingResult = false;
		StretchDebug::instance().logEarlyReturn(clipId, "refreshStretchBuffer",
			"pitchMode != Stretch || !isStretched() || reversed");
		clearStretched();
		return;
	}

	if (!buffer || buffer->empty())
	{
		++m_stretchGeneration;
		m_stretchAwaitingResult = false;
		StretchDebug::instance().logEarlyReturn(clipId, "refreshStretchBuffer",
			"no buffer or empty buffer");
		clearStretched();
		return;
	}

	const auto engineRate = Engine::audioEngine()->outputSampleRate();
	const auto key = currentStretchKey();

	{
		const auto locker = QMutexLocker{&m_stretchMutex};
		if (key == m_stretchCacheKey && m_stretchedSample)
		{
			// The current parameters are already satisfied by the cache -- a
			// drag that ended back where it started, say -- so nothing is
			// awaited anymore and the preview pending state ends here.
			m_stretchAwaitingResult = false;
			StretchDebug::instance().logEarlyReturn(clipId, "refreshStretchBuffer",
				"cache hit - key matches and stretched sample exists");
			return; // cached result still matches the current parameters
		}
	}

	// Always stretch exactly the *selected source range* of the *original*
	// buffer. Repeated stretching therefore always derives from the original
	// source, never from an already transformed result. The generation makes
	// this request the only one that may still be committed: results of any
	// earlier request are stale by the time they arrive, or already superseded
	// in the manager's queue.
	++m_stretchGeneration;

	// During a clip-edge drag the parameters change on every mouse-move. Queue
	// one job per move and the worker starts computing -- and the progress
	// dialog pops up -- before the user has let go of the button. Record that
	// work is owed instead; `endStretchRequestBatch` issues the single request
	// for the parameters the drag ended on. The generation was still bumped
	// above, so any job queued before the batch began is already unable to
	// commit its result.
	if (m_batchStretchRequests)
	{
		m_stretchRequestOwed = true;
		// The drag's final parameters are owed one request. The preview must
		// already present the audio the way that request's result will, so
		// the pending state starts here, not at the mouse release.
		m_stretchAwaitingResult = true;
		StretchDebug::instance().logEarlyReturn(clipId, "refreshStretchBuffer",
			"drag batch open - request deferred to mouse release");
		return;
	}

	StretchDebug::instance().logStretchRequestQueued(
		clipId,
		m_stretchGeneration,
		key,
		sourceStartFrame(),
		sourceEndFrame(),
		buffer->sampleRate(),
		engineRate,
		m_stretchRatio);
	// The manager delivers exactly one result for this request (success or
	// null) as long as the receiver lives, so this flag is cleared again in
	// applyStretchResult. Until then the waveform previews the finished
	// stretch's geometry (see stretchPreviewPending).
	m_stretchAwaitingResult = true;
	SampleStretchManager::instance().request(
		m_stretchResult,
		m_stretchGeneration,
		key,
		buffer,
		sourceStartFrame(),
		sourceEndFrame(),
		buffer->sampleRate(),
		engineRate,
		m_stretchRatio);
}

void SampleClip::beginStretchRequestBatch()
{
	// See the header: a drag edits the clip live but must not start a
	// computation, or the progress dialog appears while the button is held.
	m_batchStretchRequests = true;
	m_stretchRequestOwed = false;
	StretchDebug::instance().logEarlyReturn(makeClipId(this), "refreshStretchBuffer",
		"drag batch opened");
}

void SampleClip::endStretchRequestBatch()
{
	if (!m_batchStretchRequests) { return; }
	m_batchStretchRequests = false;
	const auto owed = m_stretchRequestOwed;
	m_stretchRequestOwed = false;
	StretchDebug::instance().logEarlyReturn(makeClipId(this), "refreshStretchBuffer",
		owed ? "drag batch closed - issuing the one owed request"
			 : "drag batch closed - nothing owed");
	// Re-derive from the parameters the drag ended on. `refreshStretchBuffer`
	// still checks the cache first, so a drag that ended back on parameters
	// whose stretched buffer is already cached asks for nothing.
	if (owed) { refreshStretchBuffer(); }
}

void SampleClip::applyStretchResult(uint64_t generation, uint64_t key,
	std::shared_ptr<Sample> stretched)
{
	const auto clipId = makeClipId(this);

	// Runs on the GUI thread via the receiver. A result from any but the
	// newest request is stale -- typically an earlier position of a drag whose
	// computation happened to finish later -- and must never replace what the
	// clip is waiting for.
	if (generation != m_stretchGeneration)
	{
		StretchDebug::instance().logStretchJobDiscarded(clipId, generation, key,
			"generation mismatch (expected " + std::to_string(m_stretchGeneration) + ")");
		return;
	}
	// This is the newest request's result: the manager delivers exactly one
	// per request, so whatever it carries (a buffer, or null for a failed
	// stretch), nothing is in flight for the current parameters anymore.
	m_stretchAwaitingResult = false;
	// The clip's parameters may also have moved on in ways the generation
	// counter alone does not cover (a trim during the computation changes the
	// key without a new request having been made yet).
	if (key != currentStretchKey())
	{
		StretchDebug::instance().logStretchJobDiscarded(clipId, generation, key,
			"key mismatch (current key: " + std::to_string(currentStretchKey()) + ")");
		return;
	}
	if (!stretched)
	{
		// The processor could not stretch these inputs (no SoundTouch, or a
		// degenerate range). Stay on the degraded source path; stretch mode
		// never silently resamples.
		StretchDebug::instance().logApplyStretchResult(clipId, generation, key, 0, false);
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		const auto locker = QMutexLocker{&m_stretchMutex};
		m_stretchedSample.reset();
		m_stretchCacheKey = 0;
		emit sampleChanged();
		return;
	}

	// Serialise against audio rendering so the real-time thread never observes
	// a half-swapped buffer.
	{
		const auto guard = Engine::audioEngine()->requestChangesGuard();
		const auto locker = QMutexLocker{&m_stretchMutex};
		m_stretchedSample = std::move(stretched);
		m_stretchCacheKey = key;
	}
	StretchDebug::instance().logApplyStretchResult(clipId, generation, key,
		static_cast<int>(m_stretchedSample->sampleSize()), true);
	emit sampleChanged();
}

std::shared_ptr<Sample> SampleClip::stretchedSample() const
{
	// Only hand out the stretched buffer while it still matches the clip's
	// current parameters (source range, ratio, buffer identity).
	const auto locker = QMutexLocker{&m_stretchMutex};
	if (!m_stretchedSample || m_stretchCacheKey != currentStretchKey())
	{
		return nullptr;
	}
	return m_stretchedSample;
}

bool SampleClip::hasStretchedSample() const
{
	return stretchedSample() != nullptr;
}

void SampleClip::setPitchMode(PitchMode mode)
{
	if (m_pitchMode == mode) { return; } // selecting the active mode does nothing
	const auto clipId = makeClipId(this);
	StretchDebug::instance().logPitchModeChanged(clipId, static_cast<int>(m_pitchMode), static_cast<int>(mode));
	const auto oldMode = m_pitchMode;
	m_pitchMode = mode;
	// The mode switch never changes the clip's length or the source range.
	// Switching Resample -> Stretch is a qualifying stretch trigger: the user
	// asked for pitch-preserving processing of the clip as it stands, without
	// resizing it first. The reverse switch and every other transition must
	// not schedule anything. refreshStretchBuffer() still self-checks ratio,
	// reversed state, empty buffers, the cache and open drag batches, so a
	// non-stretchable clip or an already cached result starts no job.
	if (oldMode == PitchMode::Resample && mode == PitchMode::Stretch)
	{
		refreshStretchBuffer();
	}
	else
	{
		StretchDebug::instance().logEarlyReturn(clipId, "setPitchMode",
			"pitch mode selection does not schedule stretch processing");
	}
	emit sampleChanged();
	Engine::getSong()->setModified();
}

double SampleClip::sourceFramesPerTick() const
{
	return Engine::framesPerTick(m_sample.sampleRate());
}

double SampleClip::outputFramesPerTick() const
{
	return Engine::framesPerTick(Engine::audioEngine()->outputSampleRate());
}

double SampleClip::outputFramesPerSourceFrame() const
{
	const auto ratio = m_stretchRatio;
	if (ratio <= 0.0) { return 1.0; }
	return outputFramesPerTick() / sourceFramesPerTick() * ratio;
}

double SampleClip::outputFramesFor(TimePos timelinePos) const
{
	// The clip's audible playback starts at startPosition() + startTimeOffset();
	// before that the clip plays silence. A negative start-time offset (left
	// trim) makes this positive at the clip's left edge: playback there skips
	// straight to the trimmed-in position.
	const auto ticks = static_cast<double>(timelinePos)
		- static_cast<double>(startPosition() + startTimeOffset());
	return ticks * outputFramesPerTick();
}

double SampleClip::sourceFrameAtOutputFrame(double outputFrame) const
{
	const auto scale = outputFramesPerSourceFrame();
	if (scale <= 0.0) { return static_cast<double>(sourceStartFrame()); }
	return static_cast<double>(sourceStartFrame()) + outputFrame / scale;
}

SampleClip::PlaybackPlan SampleClip::computePlaybackPlan(double startOutputFrame) const
{
	// Everything about *how* this clip is played is decided here, from the
	// explicit source range [sourceStartFrame(), sourceEndFrame()) and the
	// explicit stretch ratio. Callers pass a timeline position converted to
	// output frames with outputFramesFor(); the returned frame range, buffer and
	// resample ratio are consistent with it, so playing to a position and
	// starting at it are the same thing.
	PlaybackPlan plan;

	const auto clipId = makeClipId(this);
	const auto ratio = m_stretchRatio > 0.0 ? m_stretchRatio : 1.0;
	const auto oft = outputFramesPerTick();
	// The clip's right edge, in output frames measured from the audible start.
	const auto clipEndOutput = std::max(0.0,
		(static_cast<double>(length()) - static_cast<double>(startTimeOffset())) * oft);
	const auto start = std::max(0.0, startOutputFrame);
	const auto srcStart = static_cast<double>(sourceStartFrame());
	const auto srcEnd = static_cast<double>(std::max(sourceStartFrame(), sourceEndFrame()));

	if (start >= clipEndOutput)
	{
		StretchDebug::instance().logEarlyReturn(clipId, "computePlaybackPlan",
			"start >= clipEndOutput (nothing to play)");
		return plan; // nothing left to play
	}

	if (pitchMode() == PitchMode::Stretch)
	{
		if (const auto stretched = stretchedSample(); stretched != nullptr)
		{
			// The stretched buffer was produced from exactly the selected source
			// range at the engine rate, so its frame index *is* the output-frame
			// coordinate: stretched frame f corresponds to source frame
			// sourceFrameAtOutputFrame(f) by construction. Index it directly and
			// resample nothing -- pitch is preserved.
			const auto stretchedSize = static_cast<double>(stretched->sampleSize());
			const auto first = std::clamp(start, 0.0, stretchedSize);
			const auto last = std::clamp(std::min(clipEndOutput, stretchedSize), first, stretchedSize);
			plan.stretchedSource = stretched;
			plan.startFrame = static_cast<int>(std::lround(first));
			plan.endFrame = static_cast<int>(std::lround(last));
			plan.resampleRatio = 1.0;
			plan.totalOutputFrames = std::max(0.0, static_cast<double>(plan.endFrame - plan.startFrame));

			StretchDebug::Event logEvent;
			logEvent.sampleRate = Engine::audioEngine()->outputSampleRate();
			logEvent.originalFrames = static_cast<int>(stretchedSize);
			logEvent.clipLength = length();
			logEvent.sourceStartFrame = sourceStartFrame();
			logEvent.sourceEndFrame = sourceEndFrame();
			logEvent.stretchRatio = m_stretchRatio;
			logEvent.pitchMode = static_cast<int>(m_pitchMode);
			logEvent.planStartFrame = plan.startFrame;
			logEvent.planEndFrame = plan.endFrame;
			logEvent.planResampleRatio = plan.resampleRatio;
			logEvent.planTotalOutputFrames = plan.totalOutputFrames;
			logEvent.planHasStretchedSource = true;
			StretchDebug::instance().logComputePlaybackPlan(clipId, logEvent);

			return plan;
		}

		// No stretched buffer yet: the async stretch is still being computed
		// off-thread. Playing the source at the shifted ratio would change the
		// pitch, which is the opposite of what Stretch mode is for, so instead
		// play the source at its natural speed (ratio 1.0) -- pitch is
		// preserved, and the audio runs for its natural duration rather than
		// filling the whole clip. When the async buffer lands the branch above
		// switches to the pitch-preserving buffer at the full stretched
		// duration. This is the degraded-but-correct transition state.
		const auto naturalScale = outputFramesPerSourceFrame() / ratio; // ratio == 1
		const auto toSrc = [this, naturalScale](double outputFrame) {
			return naturalScale > 0.0
				? static_cast<double>(sourceStartFrame()) + outputFrame / naturalScale
				: static_cast<double>(sourceStartFrame());
		};
		const auto first = std::clamp(toSrc(start), srcStart, srcEnd);
		const auto last = std::clamp(toSrc(clipEndOutput), first, srcEnd);
		plan.stretchedSource = nullptr;
		plan.startFrame = static_cast<int>(std::lround(first));
		plan.endFrame = static_cast<int>(std::lround(last));
		plan.resampleRatio = 1.0;
		plan.totalOutputFrames = std::max(0.0,
			static_cast<double>(plan.endFrame - plan.startFrame) * naturalScale);

		StretchDebug::Event logEvent;
		logEvent.sampleRate = Engine::audioEngine()->outputSampleRate();
		logEvent.originalFrames = m_sample.sampleSize();
		logEvent.clipLength = length();
		logEvent.sourceStartFrame = sourceStartFrame();
		logEvent.sourceEndFrame = sourceEndFrame();
		logEvent.stretchRatio = m_stretchRatio;
		logEvent.pitchMode = static_cast<int>(m_pitchMode);
		logEvent.planStartFrame = plan.startFrame;
		logEvent.planEndFrame = plan.endFrame;
		logEvent.planResampleRatio = plan.resampleRatio;
		logEvent.planTotalOutputFrames = plan.totalOutputFrames;
		logEvent.planHasStretchedSource = false;
		StretchDebug::instance().logComputePlaybackPlan(clipId, logEvent);

		return plan;
	}

	// Resample path: the original sample is consumed at `ratio` times its
	// natural speed, which changes the pitch -- that is Resample mode's job.
	// The clip's right edge clamps how much of the source is consumed, so an
	// ordinary trim shortens the audio without touching the ratio.
	const auto first = std::clamp(sourceFrameAtOutputFrame(start), srcStart, srcEnd);
	const auto last = std::clamp(sourceFrameAtOutputFrame(clipEndOutput), first, srcEnd);
	plan.stretchedSource = nullptr;
	plan.startFrame = static_cast<int>(std::lround(first));
	plan.endFrame = static_cast<int>(std::lround(last));
	plan.resampleRatio = ratio;
	plan.totalOutputFrames = std::max(0.0, static_cast<double>(plan.endFrame - plan.startFrame) * outputFramesPerSourceFrame());

	StretchDebug::Event logEvent;
	logEvent.sampleRate = Engine::audioEngine()->outputSampleRate();
	logEvent.originalFrames = m_sample.sampleSize();
	logEvent.clipLength = length();
	logEvent.sourceStartFrame = sourceStartFrame();
	logEvent.sourceEndFrame = sourceEndFrame();
	logEvent.stretchRatio = m_stretchRatio;
	logEvent.pitchMode = static_cast<int>(m_pitchMode);
	logEvent.planStartFrame = plan.startFrame;
	logEvent.planEndFrame = plan.endFrame;
	logEvent.planResampleRatio = plan.resampleRatio;
	logEvent.planTotalOutputFrames = plan.totalOutputFrames;
	logEvent.planHasStretchedSource = false;
	StretchDebug::instance().logComputePlaybackPlan(clipId, logEvent);

	return plan;
}

// ---------------------------------------------------------------------------
// Editing operations: trim (speed-preserving) vs stretch (ratio-changing)
// ---------------------------------------------------------------------------
//
// The distinction is absolute:
//   * Trimming changes the clip length and/or the start-time offset. It never
//     touches the ratio, so the retained audio always keeps playing at the
//     speed it had before the drag.
//   * Stretching changes the ratio so that the whole playable source range
//     fills the clip's new length. It derives the ratio from the *original*
//     source range, never from a previously stretched result, so repeated
//     stretching cannot accumulate degradation.

void SampleClip::trimToLength(const TimePos& newLength)
{
	const auto clipId = makeClipId(this);
	const auto clamped = std::max(static_cast<int>(newLength), 1);

	StretchDebug::instance().logTrimToLength(clipId, clamped, sourceStartFrame(), sourceEndFrame());

	// Ordinary right-edge trim/extend at the current speed. The clip's right
	// edge marks where the retained audio ends, so the *playable source range*
	// has to shrink (or grow) by the same amount of audio: what falls off the
	// right is cut, and extending reveals more of the source again -- always at
	// the original speed. The ratio -- and therefore the playback speed and
	// pitch -- is untouched.
	//
	// Narrowing the range here is also what makes a later stretch correct: the
	// ratio a stretch computes is derived from sourceRangeTicks(), so without
	// this the stretch would fit the *original* full source into the clip and
	// resurrect audio the user had trimmed away.
	Clip::changeLength(clamped);

	// The frame the clip's new right edge lands on, using the very same
	// timeline-to-source mapping playback uses -- so this stays correct for a
	// leading start-time offset (positive or negative) and for any ratio.
	const auto retained = sourceFrameAtOutputFrame(outputFramesFor(endPosition()));
	const auto bufferSize = static_cast<int>(m_sample.sampleSize());
	m_sourceEndFrame = std::clamp(static_cast<int>(std::lround(retained)),
		sourceStartFrame(), bufferSize);
	// The trim changed the source range, so any stretch result still owed or
	// in flight no longer matches the current parameters (its cache key cannot
	// match) and nothing is owed for them: end the preview pending state now,
	// exactly as refreshStretchBuffer's invalidation paths do. The drawing
	// falls back to the playback-faithful degraded state immediately instead
	// of lingering on the preview until the stale result arrives and is
	// discarded. The trim itself never schedules processing (see below).
	m_stretchAwaitingResult = false;

	setAutoResize(false);
	// The retained source range is part of what the waveform draws, so the view
	// has to redraw even in Resample mode, where nothing else changed.
	emit sampleChanged();
	Engine::getSong()->setModified();

	// Deliberately NO refreshStretchBuffer() here. A trim is an ordinary edit,
	// never a stretch trigger: the pitch-preserving algorithm may only run for
	// an explicit stretch operation (stretchToLength / stretchFromStart). The
	// stale stretched buffer simply stops matching the new source range (its
	// cache key no longer matches), so playback falls back to the pitch-correct
	// source path and the display keeps the mapping it already had. The next
	// explicit stretch recomputes everything from the current parameters.
	StretchDebug::instance().logEarlyReturn(clipId, "trimToLength",
		"trim never schedules stretch processing");
}

void SampleClip::trimFromStart(const TimePos& newPos)
{
	// Ordinary left-edge trim/extend with the right edge anchored. This is the
	// classic content-pinned-to-the-timeline behaviour: the clip's left edge
	// slides under the audio, discarding whatever it passes. The start-time
	// offset absorbs the edge movement (it may go negative, which the playback
	// plan turns into a skip into the audio), so the retained audio keeps its
	// original speed and the right edge -- and the audio at it -- does not move.
	const auto delta = newPos - startPosition();
	const auto newLength = length() - delta;
	if (newLength < 1) { return; }
	movePosition(newPos);
	Clip::changeLength(newLength);
	setStartTimeOffset(startTimeOffset() - delta);
	setAutoResize(false);
	// See trimToLength: the changed source range (and start-time offset)
	// invalidates any owed or in-flight stretch result, so the preview
	// pending state ends here rather than when the stale result is discarded.
	m_stretchAwaitingResult = false;
	// The retained source range and the start-time offset are part of what the
	// waveform draws, so the view has to redraw -- exactly as trimToLength
	// already does. Without this the view keeps a stale frozen mapping on
	// left-edge drags and the drawing no longer matches the clip's audio.
	emit sampleChanged();
	Engine::getSong()->setModified();

	StretchDebug::instance().logTrimFromStart(makeClipId(this),
		static_cast<int>(length()), static_cast<int>(startPosition()),
		static_cast<int>(startTimeOffset()), sourceStartFrame(), sourceEndFrame());
}

void SampleClip::stretchToLength(const TimePos& newLength)
{
	const auto clipId = makeClipId(this);
	const auto clamped = std::max(static_cast<int>(newLength), 1);

	// Non-destructive stretch: a left trim (negative start-time offset) has
	// hidden part of the source, but that audio must stay recoverable. The
	// new ratio maps the still-audible source range onto the audible clip
	// duration, and the offset is rescaled with the ratio so the clip's left
	// edge keeps playing exactly the source frame it played before: the same
	// audio stays hidden, merely expressed in more (stretched) ticks. Nothing
	// is folded out of the source range, so a later left-edge reveal brings
	// the skipped audio back. Rescaling also makes repeated calls idempotent:
	// skipped / ratio is invariant, so dragging to the same length twice
	// computes the same ratio instead of drifting.
	const auto natural = sourceRangeTicks(); // timeline ticks at ratio 1
	const auto offset = static_cast<double>(startTimeOffset());
	const auto skipped = std::max(0.0, -offset);
	const auto ratioOld = m_stretchRatio > 0.0 ? m_stretchRatio : 1.0;
	const auto naturalAudible = std::max(1.0, natural - skipped / ratioOld);
	const auto leading = std::max(0, static_cast<int>(startTimeOffset()));
	// length() is still the pre-drag length here: Clip::changeLength happens
	// below, after the ratio is computed.
	const auto oldAudibleSpan = std::max(1.0, static_cast<double>(length()) - leading);
	// The left edge is the anchor of a right-edge drag, so every distance
	// measured from it scales by r = new length / old length: the audio, the
	// leading empty margin and the trailing empty margin all grow or shrink
	// by the same factor. The audio actually covering the audible span right
	// now is naturalAudible * ratioOld -- but never more than the span
	// itself, because an over-extended clip (an ordinary trim past the source
	// end) carries an empty tail that is silence, not audio. Scaling that
	// audio by r preserves the audio-to-tail relationship instead of
	// absorbing the tail (or the head) into the stretched audio.
	const auto r = static_cast<double>(clamped)
		/ std::max(1.0, static_cast<double>(length()));
	const auto audioNow = std::min(oldAudibleSpan, naturalAudible * ratioOld);
	const auto audible = std::max(1.0, audioNow * r);
	if (natural > 0.0)
	{
		m_stretchRatio = std::clamp(audible / naturalAudible, 0.01, 100.0);
		if (offset > 0.0)
		{
			// Leading empty margin, measured from the anchored left edge:
			// it scales with the drag like every other distance. Leaving it
			// fixed would let the audio grow over it and absorb the head.
			setStartTimeOffset(TimePos(std::lround(offset * r)));
		}
		else if (skipped > 0.0)
		{
			// A left trim's skipped audio stays recoverable and the left
			// edge keeps playing exactly the source frame it played before:
			// the same audio stays hidden, merely expressed in more (or
			// fewer) stretched ticks. Rescaling with the ratio also makes
			// repeated calls idempotent: skipped / ratio is invariant.
			setStartTimeOffset(
				TimePos(std::lround(offset * m_stretchRatio / ratioOld)));
		}
	}

	StretchDebug::instance().logStretchToLength(clipId, clamped, sourceStartFrame(), sourceEndFrame(), m_stretchRatio);

	Clip::changeLength(clamped);
	setAutoResize(false);
	refreshStretchBuffer();
	emit sampleChanged();
	Engine::getSong()->setModified();
}

void SampleClip::stretchFromStart(const TimePos& newPos)
{
	// Pitch-preserving left-edge stretch: the right edge stays anchored, the
	// clip's length changes, and the *whole* playable source range is
	// re-stretched to fill the new length. No audio is discarded by the
	// stretch itself -- the source range is only narrowed to what a previous
	// trim already made inaudible. Whether that ratio is rendered with a
	// pitch-preserving buffer or by resampling is decided by the clip's
	// Pitch mode, which this function does not touch -- the toolbar Stretch
	// edit mode and the context-menu Pitch mode are independent controls
	// (see the behaviour matrix in STRETCH_REPAIR_REPORT.md).
	const auto end = endPosition();
	// The timeline has no positions before tick 0 and Clip::movePosition
	// clamps there, so clamp here too -- otherwise the length computed from
	// the unclamped position would disagree with the clamped position and
	// the clip's right edge would move.
	const auto clampedPos = TimePos(std::clamp(static_cast<int>(newPos), 0,
		static_cast<int>(end) - 1));
	const auto newLength = end - clampedPos;

	// Non-destructive stretch (see stretchToLength): the skipped audio of a
	// left trim stays in the source range and the offset is rescaled with the
	// ratio so the left edge keeps playing the same source frame.
	const auto natural = sourceRangeTicks();
	const auto offset = static_cast<double>(startTimeOffset());
	const auto skipped = std::max(0.0, -offset);
	const auto ratioOld = m_stretchRatio > 0.0 ? m_stretchRatio : 1.0;
	const auto naturalAudible = std::max(1.0, natural - skipped / ratioOld);
	const auto leading = std::max(0, static_cast<int>(startTimeOffset()));
	// length() is still the pre-drag length here: movePosition and
	// Clip::changeLength happen below, after the ratio is computed.
	const auto oldAudibleSpan = std::max(1.0, static_cast<double>(length()) - leading);
	// The right edge is the anchor of a left-edge drag, so every distance
	// measured from it scales by r = new length / old length (the mirror of
	// stretchToLength, which anchors the left edge): A0' = C1 - (C1 - A0) r
	// and A1' = C1 - (C1 - A1) r. The audio sits between the leading and
	// trailing empty margins, so it scales by r too -- a trailing empty
	// region must scale proportionally and must never be absorbed into the
	// audio, and a leading empty region must scale rather than stay fixed
	// while the audio grows over the anchored right edge.
	const auto r = static_cast<double>(newLength)
		/ std::max(1.0, static_cast<double>(length()));
	const auto audioNow = std::min(oldAudibleSpan, naturalAudible * ratioOld);
	const auto audible = std::max(1.0, audioNow * r);
	if (natural > 0.0)
	{
		m_stretchRatio = std::clamp(audible / naturalAudible, 0.01, 100.0);
		if (offset > 0.0)
		{
			// Leading empty margin: it is measured from the clip's left
			// edge, which moves with this drag, and scales with r like
			// every other distance. Leaving it fixed would let the audio
			// grow over the anchored right edge and absorb the tail.
			setStartTimeOffset(TimePos(std::lround(offset * r)));
		}
		else if (skipped > 0.0)
		{
			// A left trim's skipped audio stays recoverable and the audible
			// start keeps playing the same source frame (see stretchToLength).
			setStartTimeOffset(
				TimePos(std::lround(offset * m_stretchRatio / ratioOld)));
		}
	}
	movePosition(clampedPos);
	Clip::changeLength(newLength);
	setAutoResize(false);
	refreshStretchBuffer();
	emit sampleChanged();
	Engine::getSong()->setModified();
}

void SampleClip::saveSettings( QDomDocument & _doc, QDomElement & _this )
{
	if( _this.parentNode().nodeName() == "clipboard" )
	{
		_this.setAttribute( "pos", -1 );
	}
	else
	{
		_this.setAttribute( "pos", startPosition() );
	}
	_this.setAttribute( "len", length() );
	_this.setAttribute( "muted", isMuted() );
	_this.setAttribute( "src", sampleFile() );
	_this.setAttribute( "off", startTimeOffset() );
	_this.setAttribute("autoresize", QString::number(getAutoResize()));
	if( sampleFile() == "" )
	{
		QString s;
		_this.setAttribute("data", m_sample.toBase64());
	}

	_this.setAttribute( "sample_rate", m_sample.sampleRate());
	if (const auto& c = color())
	{
		_this.setAttribute("color", c->name());
	}
	if (m_sample.reversed())
	{
		_this.setAttribute("reversed", "true");
	}
	_this.setAttribute("stretchmode", static_cast<int>(m_pitchMode));
	// The explicit editing state: which part of the source is playable and how
	// fast it plays. Both are needed to reproduce the clip's sound exactly
	// after a save/reload cycle.
	_this.setAttribute("srcstart", m_sourceStartFrame);
	_this.setAttribute("srcend", m_sourceEndFrame);
	_this.setAttribute("stretchratio", QString::number(m_stretchRatio, 'g', 17));
}




void SampleClip::loadSettings( const QDomElement & _this )
{
	if( _this.attribute( "pos" ).toInt() >= 0 )
	{
		movePosition( _this.attribute( "pos" ).toInt() );
	}

	if (const auto srcFile = _this.attribute("src"); !srcFile.isEmpty())
	{
		if (QFileInfo(PathUtil::toAbsolute(srcFile)).exists())
		{
			setSampleFile(srcFile);
		}
		else { Engine::getSong()->collectError(QString("%1: %2").arg(tr("Sample not found"), srcFile)); }
	}

	if( sampleFile().isEmpty() && _this.hasAttribute( "data" ) )
	{
		auto sampleRate = _this.hasAttribute("sample_rate") ? _this.attribute("sample_rate").toInt() :
			Engine::audioEngine()->outputSampleRate();

		auto buffer = SampleBuffer::fromBase64(_this.attribute("data"), sampleRate);
		m_sample = Sample(std::move(buffer));
	}
	changeLength( _this.attribute( "len" ).toInt() );
	setMuted( _this.attribute( "muted" ).toInt() );
	setStartTimeOffset( _this.attribute( "off" ).toInt() );
	setAutoResize(_this.attribute("autoresize", "1").toInt());

	if (_this.hasAttribute("color"))
	{
		setColor(QColor{_this.attribute("color")});
	}

	if(_this.hasAttribute("reversed"))
	{
		m_sample.setReversed(true);
		emit wasReversed(); // tell SampleClipView to update the view
	}
	if (_this.hasAttribute("stretchmode"))
	{
		m_pitchMode = static_cast<PitchMode>(_this.attribute("stretchmode").toInt());
	}
	// missing attribute => old projects keep Resample (existing playback path)

	// Restore the explicit editing state (which part of the source is playable
	// and at what speed). Loading the sample above reset it to the whole buffer
	// at ratio 1, and projects saved before stretching existed simply have no
	// such attributes, so the defaults reproduce the old behaviour exactly.
	m_sourceStartFrame = std::max(0, _this.attribute("srcstart", "0").toInt());
	m_sourceEndFrame = std::max(0, _this.attribute("srcend", "0").toInt());
	m_stretchRatio = _this.attribute("stretchratio", "1").toDouble();
	if (!(m_stretchRatio > 0.0)) { m_stretchRatio = 1.0; }

        // Diagnostic: record exactly what was deserialized so a GUI session
        // can be proven to have loaded the intended pitch mode and range.
        StretchDebug::instance().logEarlyReturn(makeClipId(this), "loadSettings",
            QString("parsed stretchmode=%1 srcstart=%2 srcend=%3 stretchratio=%4 len=%5 off=%6")
                .arg(static_cast<int>(m_pitchMode))
                .arg(m_sourceStartFrame).arg(m_sourceEndFrame)
                .arg(m_stretchRatio).arg(length()).arg(startTimeOffset())
                .toStdString());
	// clips stretch only when a qualifying operation later touches them.
	// Undo/redo, direct XML deserialization (e.g. clipboard paste, unit tests),
	// and any other restore path may schedule work -- refreshStretchBuffer()
	// still self-checks ratio, reversed state, empty buffers and the cache, so
	// a non-stretchable restored state starts no job.
	const auto song = Engine::getSong();
	if (!song->isLoadingProject())
	{
		refreshStretchBuffer();
	}
	else
	{
		StretchDebug::instance().logEarlyReturn(makeClipId(this), "loadSettings",
			"project load never schedules stretch processing");
	}
}




gui::ClipView * SampleClip::createView( gui::TrackView * _tv )
{
	return new gui::SampleClipView( this, _tv );
}


} // namespace lmms
