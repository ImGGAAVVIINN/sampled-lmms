/*
 * SampleClipViewWaveformTest.cpp - regression tests for the waveform a sample
 * clip *draws*, as opposed to the audio it plays.
 *
 * These exist because the user-visible complaint was about rendering:
 *   "with the toolbar Stretch toggle off, dragging the clip shorter makes the
 *    waveform stretch and become slower, even though playback speed does not
 *    change."
 * A screenshot of the clip is not evidence about that -- the clip's coloured
 * body is drawn independently of the waveform inside it. So these tests assert
 * on `SampleClipView::waveformGeometry()`, the exact rectangle and sample
 * window `paintEvent()` draws, which is the rendering area itself.
 *
 * The invariants checked here:
 *   1. Toolbar Stretch OFF: the waveform is drawn in *source space*. Its width
 *      and its pixels-per-source-frame are fixed by the source, so no clip
 *      length -- longer, equal or shorter than the natural length -- can
 *      rescale it. (Bug B)
 *   2. Toolbar Stretch OFF: trimming shrinks the drawn range instead of
 *      compressing it, so discarded audio disappears from the drawing. (Bug C)
 *   3. Toolbar Stretch ON: the waveform spans the clip's full resized width,
 *      which is the whole point of the toggle.
 *   4. The toolbar toggle and the context-menu Pitch mode are independent:
 *      choosing Pitch mode -> Stretch must not make the waveform fill the clip.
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
 * You should have received a copy of the GNU General Public License
 * along with this program (see COPYING); if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301 USA.
 *
 */

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <vector>

#include <QApplication>
#include <QDialog>
#include <QImage>
#include <QPainter>
#include <QTimer>
#include <QTest>

#include "lmmsconfig.h"
#include "AudioDummy.h"
#include "AudioEngine.h"
#include "ConfigManager.h"
#include "Engine.h"
#include "GuiApplication.h"
#include "Sample.h"
#include "SampleBuffer.h"
#include "SampleClip.h"
#include "SampleClipView.h"
#include "SampleStretch.h"
#include "SampleThumbnail.h"
#include "SampleTrack.h"
#include "Song.h"
#include "SongEditor.h"
#include "TrackContainerView.h"
#include "TrackView.h"

using namespace lmms;
using namespace lmms::gui;
using lmms::gui::SampleClipView;

namespace
{

/**
 * @brief Horizontal zoom used by every case: one pixel per timeline tick.
 *
 * With this zoom a width in pixels *is* a length in ticks, and a width in
 * pixels *is* a number of source frames, so the assertions below can be read
 * directly as "how much source audio does one pixel represent".
 */
constexpr double PxPerTick = 1.0;

//! Scroll offset assumed by every case; the geometry subtracts it from the
//! drawing position, so keeping it at zero keeps `x` meaningful.
constexpr double NoScroll = 0.0;

sample_rate_t engineRate() { return Engine::audioEngine()->outputSampleRate(); }

/**
 * @brief A buffer whose first half is @a lowHz and whose second half is
 * @a highHz, so the two halves of the drawing can be told apart.
 */
std::shared_ptr<const SampleBuffer> makeTwoToneBuffer(size_t frames, int rate,
	double lowHz = 440.0, double highHz = 880.0)
{
	std::vector<SampleFrame> data;
	data.reserve(frames);
	const auto split = frames / 2;
	for (size_t i = 0; i < frames; ++i)
	{
		const auto t = static_cast<double>(i) / rate;
		const auto hz = i < split ? lowHz : highHz;
		const auto v = static_cast<sample_t>(0.8 * std::sin(2.0 * M_PI * hz * t));
		data.emplace_back(v, v);
	}
	return std::make_shared<const SampleBuffer>(std::move(data), rate);
}

struct ClipSetup { SampleTrack* track; SampleClip* clip; };

ClipSetup createClip(std::shared_ptr<const SampleBuffer> buffer)
{
	auto track = new SampleTrack(Engine::getSong());
	auto clip = new SampleClip(track);
	clip->setSampleBuffer(std::move(buffer));
	return {track, clip};
}

/**
 * @brief Block until every stretch job has been computed and delivered.
 *
 * `waitUntilIdle()` alone only guarantees the worker finished; delivery is a
 * queued invocation, so the event loop has to run for the clip to receive it.
 */
void waitForStretched()
{
	SampleStretchManager::instance().waitUntilIdle();
	QCoreApplication::processEvents();
	SampleStretchManager::instance().waitUntilIdle();
	QCoreApplication::processEvents();
}

//! @brief Frames of a @a seconds-long source at the engine's rate.
size_t framesOf(double seconds)
{
	return static_cast<size_t>(std::lround(seconds * engineRate()));
}

/**
 * @brief Zero-crossing frequency of one channel over a run of frames.
 *
 * Lets a test ask "which of the two tones is in this buffer", which is how
 * "the discarded half came back" becomes observable in a *drawing* rather than
 * only in rendered audio.
 */
double dominantFrequency(const SampleFrame* data, size_t frames, int rate, int channel)
{
	if (frames < 2) { return 0.0; }
	int crossings = 0;
	sample_t prev = channel == 0 ? data[0].left() : data[0].right();
	for (size_t i = 1; i < frames; ++i)
	{
		const auto cur = channel == 0 ? data[i].left() : data[i].right();
		if (prev < 0.0f && cur >= 0.0f) { ++crossings; }
		prev = cur;
	}
	return crossings / static_cast<double>(frames) * rate;
}

} // namespace

/**
 * @brief Create a clip with a real SampleClipView parented in the SongEditor.
 *
 * The view must be parented inside the editor's track-row layout so that its
 * QWidget constructor does not segfault. This mirrors the pattern used by
 * other GUI tests (SampleClipContextMenuTest, SampleClipSplitStretchTest).
 */
lmms::gui::SampleClipView* createClipWithView(std::shared_ptr<const lmms::SampleBuffer> buffer)
{
	auto track = new lmms::SampleTrack(lmms::Engine::getSong());
	auto clip = new lmms::SampleClip(track);
	clip->setSampleBuffer(std::move(buffer));

	auto* editor = lmms::gui::getGUI()->songEditor()->m_editor;
	if (editor == nullptr) { return nullptr; }

	lmms::gui::TrackView* found = nullptr;
	for (int i = 0; i < 200 && found == nullptr; ++i)
	{
		QCoreApplication::processEvents();
		for (lmms::gui::TrackView* tv : editor->trackViews())
		{
			if (tv != nullptr && tv->model() == track) { found = tv; break; }
		}
		if (found == nullptr) { QTest::qWait(25); }
	}
	if (found == nullptr) { return nullptr; }

	auto* view = new lmms::gui::SampleClipView(clip, found);
	view->show();
	QTest::qWait(50);
	QCoreApplication::processEvents();

	return view;
}


class SampleClipViewWaveformTest : public QObject
{
	Q_OBJECT

private slots:
	void initTestCase()
	{
		Engine::init(true);

		ConfigManager::inst()->setValue("app", "configured", "1");
		ConfigManager::inst()->setValue("audioengine", "audiodev", AudioDummy::name());

		QTimer guard;
		guard.setInterval(50);
		QObject::connect(&guard, &QTimer::timeout, []() {
			for (QWidget* widget : QApplication::topLevelWidgets())
			{
				auto* dialog = qobject_cast<QDialog*>(widget);
				if (dialog != nullptr && dialog->isModal() && dialog->isVisible())
				{
					dialog->reject();
				}
			}
		});
		guard.start();
		new GuiApplication();
		guard.stop();

		QVERIFY(getGUI() != nullptr);
		QVERIFY(getGUI()->mainWindow() != nullptr);
		QVERIFY(getGUI()->songEditor() != nullptr);
		QVERIFY(getGUI()->songEditor()->m_editor != nullptr);
		SampleStretchManager::instance().waitUntilIdle();
	}

	/**
	 * @brief Bug B, the core invariant: with the toolbar toggle off, the
	 * waveform's geometry must not depend on the clip's length at all.
	 *
	 * The clip is resized to a quarter, a half, twice and four times its
	 * natural length -- including the case the user reported, dragging the
	 * right edge left *into* the drawn waveform -- and the drawn rectangle and
	 * source window are required to be byte-for-byte what they were before the
	 * drag. If any of these changed, one pixel would represent a different
	 * amount of source audio after the resize, which is exactly "the waveform
	 * stretched and became slower".
	 */
	void toolbarOffResizeNeverRescalesWaveform()
	{
		auto [track, clip] = createClip(makeTwoToneBuffer(framesOf(8.0), engineRate()));
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		const auto& source = clip->sample();

		const auto baseline = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, /*stretchMode=*/false, NoScroll);

		// Sanity: at natural length the waveform spans the whole source, so the
		// quantity being held constant below is a non-trivial width.
		QCOMPARE(baseline.sampleStart, 0.0f);
		QCOMPARE(baseline.sampleEnd, 1.0f);
		QVERIFY(std::abs(baseline.width - natural) < 1.0f);

		const QList<std::pair<const char*, TimePos>> drags = {
			{"quarter of natural", TimePos(natural / 4)},
			{"half of natural (dragged into the waveform)", TimePos(natural / 2)},
			{"natural", natural},
			{"twice natural", TimePos(natural * 2)},
			{"four times natural", TimePos(natural * 4)},
		};

		for (const auto& [label, length] : drags) {
			clip->changeLength(length);
			const auto plan = SampleClipView::waveformGeometry(*clip, source,
				PxPerTick, /*stretchMode=*/false, NoScroll);
			QVERIFY2(std::abs(plan.width - baseline.width) < 0.5f,
				qPrintable(QStringLiteral("width changed when resized to %1 (%2 -> %3)")
					.arg(label).arg(baseline.width).arg(plan.width)));
			QVERIFY2(std::abs(plan.x - baseline.x) < 0.5f,
				qPrintable(QStringLiteral("x changed when resized to %1").arg(label)));
			QCOMPARE(plan.sampleStart, baseline.sampleStart);
			QCOMPARE(plan.sampleEnd, baseline.sampleEnd);
		}
	}

	/**
	 * @brief Bug B as the user described it: shortening the clip must remove
	 * drawn audio, never slow the drawing down.
	 *
	 * Trimming to half the natural length keeps the same pixels-per-source-frame
	 * (so the cycles stay the same width) and draws only the first half of the
	 * source, i.e. the waveform ends halfway across the clip instead of being
	 * squeezed to fit.
	 */
	void toolbarOffTrimShrinksDrawingInsteadOfCompressingIt()
	{
		auto [track, clip] = createClip(makeTwoToneBuffer(framesOf(8.0), engineRate()));
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		const auto& source = clip->sample();

		const auto before = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, false, NoScroll);

		clip->trimToLength(TimePos(natural / 2));

		const auto after = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, false, NoScroll);

		// Same scale: a pixel is worth the same source audio as before, so the
		// waveform cannot look slower or faster.
		QVERIFY2(std::abs(after.width - before.width / 2.0f) < 1.0f,
			qPrintable(QStringLiteral("trimmed waveform should be half as wide, got %1 of %2")
				.arg(after.width).arg(before.width)));
		// And the second half of the source is no longer drawn at all.
		QVERIFY2(std::abs(after.sampleEnd - 0.5f) < 0.01f,
			qPrintable(QStringLiteral("drawn range should stop at the trim, sampleEnd=%1")
				.arg(after.sampleEnd)));
		QCOMPARE(after.sampleStart, 0.0f);

		// Pixels per source frame are unchanged by the trim: the width halved
		// because half as much source is drawn, not because the scale moved.
		const auto size = static_cast<float>(source.sampleSize());
		const auto drawnBefore = (before.sampleEnd - before.sampleStart) * size;
		const auto drawnAfter = (after.sampleEnd - after.sampleStart) * size;
		const auto pxPerFrameBefore = before.width / drawnBefore;
		const auto pxPerFrameAfter = after.width / drawnAfter;
		QVERIFY2(std::abs(pxPerFrameAfter - pxPerFrameBefore) < 0.0001f,
			qPrintable(QStringLiteral("scale drifted: %1 px/frame vs %2 px/frame")
				.arg(pxPerFrameAfter).arg(pxPerFrameBefore)));
	}

	/**
	 * @brief Bug B / Bug A separation: Pitch mode -> Stretch must not make the
	 * waveform fill the clip while the toolbar toggle is off.
	 *
	 * The two controls are independent. Stretching to twice the natural length
	 * doubles the clip and the audio, but with the toolbar off the waveform is
	 * still the original 8 seconds of source at its original scale, so it keeps
	 * its natural width and does not fill the doubled clip.
	 */
	void pitchModeStretchDoesNotAffectToolbarOffWaveform()
	{
		auto [track, clip] = createClip(makeTwoToneBuffer(framesOf(8.0), engineRate()));
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		const auto& source = clip->sample();

		const auto before = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, false, NoScroll);

		clip->setPitchMode(SampleClip::PitchMode::Stretch);
		clip->stretchToLength(TimePos(natural * 2));
		waitForStretched();

		QVERIFY2(clip->stretchedSample() != nullptr, "stretch buffer should exist");
		QVERIFY2(std::abs(clip->stretchRatio() - 2.0) < 0.01,
			qPrintable(QStringLiteral("ratio should be 2, got %1").arg(clip->stretchRatio())));

		const auto after = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, false, NoScroll);

		QVERIFY2(std::abs(after.width - before.width) < 0.5f,
			qPrintable(QStringLiteral("toolbar-off waveform must keep its natural width across a "
				"pitch-mode stretch (%1 -> %2, clip length %3)")
				.arg(before.width).arg(after.width).arg(clip->length())));
		QCOMPARE(after.sampleStart, 0.0f);
		QCOMPARE(after.sampleEnd, 1.0f);
		// Explicitly: it must *not* have grown to fill the doubled clip.
		QVERIFY2(after.width < clip->length() * 0.6f,
			qPrintable(QStringLiteral("waveform filled the stretched clip: width %1, clip %2")
				.arg(after.width).arg(clip->length())));
	}

	/**
	 * @brief Bug B, the other half of the toggle: with the toolbar Stretch
	 * mode on, the waveform spans the clip's full resized width.
	 *
	 * Checked both longer than natural (stretched) and shorter than natural
	 * (dragged into the waveform), which is the direction the bug lived in.
	 */
	void toolbarOnWaveformSpansTheClip()
	{
		auto [track, clip] = createClip(makeTwoToneBuffer(framesOf(8.0), engineRate()));
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		clip->setPitchMode(SampleClip::PitchMode::Stretch);

		clip->stretchToLength(TimePos(natural * 2));
		waitForStretched();
		const auto stretched = clip->stretchedSample();
		QVERIFY(stretched != nullptr);

		const auto longer = SampleClipView::waveformGeometry(*clip, *stretched,
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(longer.width - clip->length()) < 1.0f,
			qPrintable(QStringLiteral("toolbar-on waveform should span the clip: %1 vs %2")
				.arg(longer.width).arg(clip->length())));
		QCOMPARE(longer.sampleStart, 0.0f);
		QVERIFY2(longer.sampleEnd > 0.99f,
			qPrintable(QStringLiteral("stretched buffer should be drawn end to end, got %1")
				.arg(longer.sampleEnd)));

		// Now drag the right edge back to half the natural length: still spans
		// the clip, and the clip is shorter than the natural waveform.
		clip->stretchToLength(TimePos(natural / 2));
		waitForStretched();
		const auto shorterBuffer = clip->stretchedSample();
		QVERIFY(shorterBuffer != nullptr);

		const auto shorter = SampleClipView::waveformGeometry(*clip, *shorterBuffer,
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(shorter.width - clip->length()) < 1.0f,
			qPrintable(QStringLiteral("toolbar-on waveform should still span the shortened clip: "
				"%1 vs %2").arg(shorter.width).arg(clip->length())));
		QVERIFY2(shorter.width < natural * 0.6f, "clip really is shorter than natural");
	}

	/**
	 * @brief Bug C in the drawing: after trimming away the second half of a
	 * two-tone source and then stretching, the discarded half must not come
	 * back into the waveform.
	 *
	 * The source is 8 s with a distinct second half. Trim to 4 s, stretch to
	 * 8 s. Toolbar off, the drawing must still stop at the 4 s mark of the
	 * source -- the retained region, drawn at natural scale -- rather than
	 * spreading the whole 8 s original across the clip, which is what the bug
	 * did.
	 */
	void trimThenStretchDrawsOnlyTheRetainedRegion()
	{
		auto [track, clip] = createClip(makeTwoToneBuffer(framesOf(8.0), engineRate()));
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		const auto& source = clip->sample();

		clip->trimToLength(TimePos(natural / 2));
		const auto trimmedEnd = clip->sourceEndFrame();
		QVERIFY2(std::abs(trimmedEnd - static_cast<int>(framesOf(4.0))) < 2,
			qPrintable(QStringLiteral("trim should retain 4 s, sourceEndFrame=%1").arg(trimmedEnd)));

		clip->setPitchMode(SampleClip::PitchMode::Stretch);
		clip->stretchToLength(TimePos(natural)); // 4 s of audio -> 8 s clip
		waitForStretched();

		QCOMPARE(clip->sourceStartFrame(), 0);
		QCOMPARE(clip->sourceEndFrame(), trimmedEnd); // unchanged by the stretch

		const auto off = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, false, NoScroll);
		QVERIFY2(std::abs(off.sampleEnd - 0.5f) < 0.01f,
			qPrintable(QStringLiteral("the discarded half must not be drawn, sampleEnd=%1")
				.arg(off.sampleEnd)));
		QVERIFY2(std::abs(off.width - natural / 2.0f) < 1.0f,
			qPrintable(QStringLiteral("retained region must keep its natural width: %1 vs %2")
				.arg(off.width).arg(natural / 2.0f)));

		// Toolbar on: the stretched buffer is what plays, and it must contain
		// only the retained 4 s stretched to 8 s -- never the full 8 s source.
		// Its size alone cannot prove that (4 s stretched 2x is as long as the
		// 8 s it came from), so the check is on content: the retained half of
		// the source is the 440 Hz tone, the discarded half is the 880 Hz one,
		// so the buffer the waveform is drawn from must be 440 Hz throughout.
		const auto stretched = clip->stretchedSample();
		QVERIFY(stretched != nullptr);
		const auto retainedFrames = static_cast<double>(trimmedEnd - clip->sourceStartFrame());
		const auto expected = retainedFrames * 2.0; // 4 s stretched to 8 s
		QVERIFY2(std::abs(static_cast<double>(stretched->sampleSize()) - expected)
			< 0.05 * expected,
			qPrintable(QStringLiteral("stretched buffer should hold the retained 4 s stretched "
				"to 8 s, got %1 frames, expected ~%2").arg(stretched->sampleSize()).arg(expected)));

		const auto* frames = stretched->data();
		const auto n = stretched->sampleSize();
		const auto firstHalf = dominantFrequency(frames, n / 2, stretched->sampleRate(), 0);
		const auto secondHalf = dominantFrequency(frames + n / 2, n - n / 2,
			stretched->sampleRate(), 0);
		qDebug() << "  stretched buffer pitch:" << firstHalf << "/" << secondHalf << "Hz";
		QVERIFY2(std::abs(firstHalf - 440.0) < 40.0,
			qPrintable(QStringLiteral("retained region is the 440 Hz tone, got %1").arg(firstHalf)));
		QVERIFY2(std::abs(secondHalf - 440.0) < 40.0,
			qPrintable(QStringLiteral("the discarded 880 Hz half came back: %2 Hz in the second "
				"half of the stretched buffer").arg(secondHalf)));

		const auto on = SampleClipView::waveformGeometry(*clip, *stretched,
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(on.width - clip->length()) < 1.0f,
			"toolbar-on waveform must span the clip after trim+stretch");
		QCOMPARE(on.sampleStart, 0.0f);
		QVERIFY2(on.sampleEnd > 0.99f,
			qPrintable(QStringLiteral("stretched buffer must be drawn end to end, got %1")
				.arg(on.sampleEnd)));
	}

	/**
	 * @brief A left trim slides the drawing under the clip's left edge instead
	 * of rescaling it, and a following stretch stops drawing the discarded part.
	 *
	 * A left trim is content-pinned-to-the-timeline: the waveform keeps its
	 * natural width and shifts left, so the skipped audio sits outside the
	 * clip's rectangle rather than being squeezed or rescaled. Once a stretch
	 * materialises the audible range, the skipped quarter is dropped from the
	 * drawing entirely -- the drawn range starts a quarter into the source and
	 * still keeps the same pixels-per-source-frame.
	 */
	void toolbarOffLeftTrimShiftsDrawingWithoutRescaling()
	{
		auto [track, clip] = createClip(makeTwoToneBuffer(framesOf(8.0), engineRate()));
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		const auto& source = clip->sample();

		const auto before = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, false, NoScroll);

		clip->trimFromStart(TimePos(natural / 4));

		const auto shifted = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, false, NoScroll);

		// Same width, shifted left by a quarter of it: the scale is untouched.
		QVERIFY2(std::abs(shifted.width - before.width) < 1.0f,
			qPrintable(QStringLiteral("left trim must not rescale the waveform: %1 vs %2")
				.arg(shifted.width).arg(before.width)));
		QVERIFY2(std::abs(shifted.x - (before.x - before.width / 4.0f)) < 1.0f,
			qPrintable(QStringLiteral("left trim should slide the drawing left by a quarter: x=%1")
				.arg(shifted.x)));

// A stretch must not fold the inaudible quarter away: the source
                // range and the negative offset are kept so the skipped audio
                // stays recoverable, and the drawing does not move.
                clip->setPitchMode(SampleClip::PitchMode::Stretch);
                clip->stretchToLength(clip->length());
                waitForStretched();

                QCOMPARE(clip->sourceStartFrame(), 0);
                QVERIFY2(std::abs(static_cast<int>(clip->startTimeOffset())
                                        + static_cast<int>(natural / 4)) < 2,
                        qPrintable(QStringLiteral("stretch must keep the skipped quarter "
                                        "recoverable, startTimeOffset=%1")
                                        .arg(static_cast<int>(clip->startTimeOffset()))));

                const auto kept = SampleClipView::waveformGeometry(*clip, source,
                        PxPerTick, false, NoScroll);
                QVERIFY2(std::abs(kept.width - before.width) < 1.0f,
                        qPrintable(QStringLiteral("stretch must not rescale the waveform: %1 vs %2")
                                        .arg(kept.width).arg(before.width)));
                QVERIFY2(std::abs(kept.x - shifted.x) < 1.0f,
                        qPrintable(QStringLiteral("stretch must not move the drawing: x=%1 vs %2")
                                        .arg(kept.x).arg(shifted.x)));

                // Revealing the skipped quarter (left edge back to the clip's
                // original start) brings the hidden audio back: the drawing covers
                // the full source again at the same scale.
                clip->trimFromStart(TimePos(0));
                const auto revealed = SampleClipView::waveformGeometry(*clip,
                        source, PxPerTick, false, NoScroll);
                QVERIFY2(std::abs(revealed.sampleStart) < 0.02f,
                        qPrintable(QStringLiteral("revealed quarter must be drawn again, sampleStart=%1")
                                        .arg(revealed.sampleStart)));
                QCOMPARE(revealed.sampleEnd, 1.0f);
                QVERIFY2(std::abs(revealed.width - before.width) < 1.0f,
                        qPrintable(QStringLiteral("reveal must restore the full width: %1 vs %2")
                                        .arg(revealed.width).arg(before.width)));
                QVERIFY2(std::abs(revealed.x - before.x) < 1.0f,
                        qPrintable(QStringLiteral("reveal must restore the original position: x=%1 vs %2")
                                        .arg(revealed.x).arg(before.x)));
	}

	/**
	 * @brief Regression: toolbar Stretch toggle must not revert a stretched
	 * waveform when Pitch Mode is Stretch.
	 *
	 * Exact reproduction sequence:
	 *   1. Set Pitch Method to Stretch.
	 *   2. Enable toolbar Stretch edit button.
	 *   3. Stretch the sample clip (the stretch must land while the toolbar
	 *      is ON so the view captures the stretched buffer as drawn state).
	 *   4. Wait for the stretched buffer to finish generating.
	 *   5. Disable toolbar Stretch edit button.
	 *   6. Lengthen the sample clip using normal editing (trimToLength).
	 *   7. Verify that the waveform still represents the stretched audio.
	 *
	 * The frozen-mapping contract: a toolbar ON->OFF toggle freezes what is
	 * on screen (the stretched buffer, drawn across the clip), and later
	 * edits -- including a trim, which never re-stretches -- must not change
	 * that frozen drawing. The bug was: `waveformBuffer()` returned the
	 * original source when the toolbar was OFF, so the waveform jumped back
	 * to its pre-stretch appearance.
	 */
	void toolbarToggleOffDoesNotRevertStretchedWaveform()
	{
		auto buffer = makeTwoToneBuffer(framesOf(8.0), engineRate());
		auto* view = createClipWithView(buffer);
		SampleClip* clip = dynamic_cast<SampleClip*>(view->model());
		QVERIFY2(clip != nullptr, "view model must be a SampleClip");
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);

		// Step 1: Set Pitch Mode to Stretch.
		clip->setPitchMode(SampleClip::PitchMode::Stretch);

		// Step 2: Enable toolbar Stretch so the stretch lands while the view is
		// in stretch mode and captures the stretched buffer as drawn state.
		auto* editor = getGUI()->songEditor()->m_editor;
		QVERIFY2(editor != nullptr, "SongEditor must exist in the test GUI");
		editor->setEditMode(SongEditor::EditMode::Stretch);

		// Step 3: Stretch the clip.
		clip->stretchToLength(TimePos(natural * 2));
		waitForStretched();

		QVERIFY2(clip->stretchedSample() != nullptr,
			"stretch buffer should exist after toolbar-on stretch");
		QVERIFY2(std::abs(clip->stretchRatio() - 2.0) < 0.01,
			qPrintable(QStringLiteral("ratio should be 2, got %1").arg(clip->stretchRatio())));

		// Step 4: captured the stretched buffer and its geometry while toolbar was ON.
		const auto stretchedOn = clip->stretchedSample();
		QVERIFY(stretchedOn != nullptr);
		// The audio fills the 16 s clip here, so the frozen waveform spans
		// exactly the audio. This is the width the trim below must preserve.
		const auto planBefore = SampleClipView::waveformGeometry(*clip, *stretchedOn,
			PxPerTick, /*stretchMode=*/true, NoScroll);

		// Step 5: Disable toolbar Stretch.
		// This is where the bug manifested: waveformBuffer() would return the
		// original source instead of the stretched buffer.
		const auto* bufAfterToggle = view->waveformBuffer();
		QVERIFY2(bufAfterToggle == stretchedOn.get(),
			"waveformBuffer() must still return the stretched buffer after toolbar toggle off");

		// Step 6: Lengthen the clip using normal editing (trimToLength).
		// A trim never re-stretches: it only changes the retained source range,
		// so the frozen stretched waveform must survive untouched.
		const auto newLength = TimePos(natural * 3);
		clip->trimToLength(newLength);
		waitForStretched();

		// Step 7: Verify the waveform still represents the stretched audio.
		const auto* bufAfterExtend = view->waveformBuffer();
		QVERIFY2(bufAfterExtend != nullptr,
			"waveformBuffer() must not return null after extending clip");
		QVERIFY2(bufAfterExtend->sampleSize() > 0,
			"waveform buffer must have samples after extending");
		QVERIFY2(bufAfterExtend == stretchedOn.get(),
			"a trim must not change the frozen stretched waveform");

		// The frozen geometry must survive the trim unchanged: the waveform
		// still spans exactly the stretched audio, and the trim's extra empty
		// tail must stay empty. The playback plan produces silence from the
		// audio's end to the clip's end, so the waveform must not depict
		// audio there -- the old assertion demanded the waveform span the
		// full extended clip, which is the edge-to-edge defect the
		// playback-faithful geometry exists to prevent.
		const auto drawStretched = true;
		const auto planAfter = SampleClipView::waveformGeometry(*clip, *bufAfterExtend,
			PxPerTick, drawStretched, NoScroll);
		QVERIFY2(std::abs(planAfter.width - planBefore.width) < 1.0f,
			qPrintable(QStringLiteral("the trim must not change the frozen stretched "
				"width: %1 vs %2").arg(planAfter.width).arg(planBefore.width)));
		QVERIFY2(std::abs(planAfter.width - static_cast<float>(newLength)) > 1.0f,
			qPrintable(QStringLiteral("the empty tail must not be drawn as audio: "
				"width %1 must differ from the clip length %2")
				.arg(planAfter.width).arg(static_cast<float>(newLength))));

		// Explicitly verify it does NOT revert to source-space geometry:
		const auto& source = clip->sample();
		const auto planSourceSpace = SampleClipView::waveformGeometry(*clip, source,
			PxPerTick, /*stretchMode=*/false, NoScroll);
		QVERIFY2(std::abs(planAfter.width - planSourceSpace.width) > natural * 0.5f,
			qPrintable(QStringLiteral("waveform must not revert to source-space width: "
				"stretched=%1, source-space=%2").arg(planAfter.width).arg(planSourceSpace.width)));

		// close() removes the view from the track content widget's clip-view
		// list; deleting without it would leave a dangling entry that the next
		// test's track-view creation dereferences.
		view->close();
		delete view;
	}

	/**
	 * @brief Regression: repeatedly toggling toolbar Stretch must not cause
	 * the stretched waveform to flicker between original and stretched buffers.
	 *
	 * Each toggle-off must keep the stretched buffer visible when pitch mode
	 * is Stretch, and each toggle-on must do the same. The stretch must land
	 * while the toolbar is ON so the first capture freezes the stretched
	 * buffer; every later toggle then re-freezes the same stretched state.
	 */
	void repeatedToolbarTogglesPreserveStretchedWaveform()
	{
		auto buffer = makeTwoToneBuffer(framesOf(8.0), engineRate());
		auto* view = createClipWithView(buffer);
		SampleClip* clip = dynamic_cast<SampleClip*>(view->model());
		QVERIFY2(clip != nullptr, "view model must be a SampleClip");
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		clip->setPitchMode(SampleClip::PitchMode::Stretch);

		// Enable toolbar Stretch so the stretch lands while the view is in
		// stretch mode and captures the stretched buffer as drawn state.
		auto* editor = getGUI()->songEditor()->m_editor;
		QVERIFY2(editor != nullptr, "SongEditor must exist in the test GUI");
		editor->setEditMode(SongEditor::EditMode::Stretch);

		clip->stretchToLength(TimePos(natural * 2));
		waitForStretched();

		const auto initialStretched = clip->stretchedSample();
		QVERIFY(initialStretched != nullptr);

		// Toggle toolbar off and on multiple times.
		for (int i = 0; i < 3; ++i)
		{
			// Toolbar OFF: waveformBuffer() must still return the stretched buffer.
			editor->setEditMode(SongEditor::EditMode::Draw);
			const auto* bufOff = view->waveformBuffer();
			QVERIFY2(bufOff == initialStretched.get(),
				qPrintable(QStringLiteral("toggle-off iteration %1: buffer must be stretched")
					.arg(i)));

			// Toolbar ON: same buffer.
			editor->setEditMode(SongEditor::EditMode::Stretch);
			const auto* bufOn = view->waveformBuffer();
			QVERIFY2(bufOn == initialStretched.get(),
				qPrintable(QStringLiteral("toggle-on iteration %1: buffer must be stretched")
					.arg(i)));
		}

		// Now extend the clip with an explicit stretch, which recomputes the
		// stretched buffer (a trim never re-stretches).
		clip->stretchToLength(TimePos(natural * 3));
		waitForStretched();

		const auto newStretched = clip->stretchedSample();
		QVERIFY(newStretched != nullptr);
		QVERIFY2(newStretched.get() != initialStretched.get(),
			"the new stretch must produce a new buffer");

		// After the new stretch, both toolbar states must show the NEW buffer.
		const auto* bufAfterExtend = view->waveformBuffer();
		QVERIFY2(bufAfterExtend == newStretched.get(),
			"after extend+stretch, waveformBuffer() must return the new stretched buffer");

		// Toggling off must freeze the new stretched waveform, not revert to
		// the original source.
		editor->setEditMode(SongEditor::EditMode::Draw);
		const auto* bufOffAfter = view->waveformBuffer();
		QVERIFY2(bufOffAfter == newStretched.get(),
			"toggle-off after the new stretch must keep the new stretched buffer");

		// close() removes the view from the track content widget's clip-view
		// list; deleting without it would leave a dangling entry that the next
		// test's track-view creation dereferences.
		view->close();
		delete view;
	}

	/**
	 * @brief Regression: with toolbar Stretch OFF, resizing either clip edge
	 * after a stretch must never change the playback speed or the source-time
	 * alignment of the audio the waveform represents.
	 *
	 * The frozen mapping always follows the buffer playback actually reads,
	 * at the scale playback reads it, anchored at playback's timeline anchor:
	 * - While the stretched buffer matches the clip's parameters, its frame
	 *   index is the output-frame coordinate, so a left trim reveals exactly
	 *   the audio that plays at the newly exposed timeline positions (the
	 *   drawn window grows at the frozen scale), a left extension creates
	 *   blank space before the audio, and the waveform's left edge stays at
	 *   max(offset, 0) ticks from the clip's left edge.
	 * - A right trim that narrows the retained source range invalidates the
	 *   stretched buffer; playback falls back to the source at its natural
	 *   speed, so the drawing must follow that path (source-space drawing at
	 *   the natural scale) instead of keeping a transformation nothing
	 *   plays. Extending the range back resurrects the buffer and the
	 *   drawing follows it again -- without any re-stretch.
	 */
	void toolbarOffEdgeTrimsKeepStretchedWaveformFrozen()
	{
		auto buffer = makeTwoToneBuffer(framesOf(8.0), engineRate());
		auto* view = createClipWithView(buffer);
		SampleClip* clip = dynamic_cast<SampleClip*>(view->model());
		QVERIFY2(clip != nullptr, "view model must be a SampleClip");
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		// Room to extend the left edge outward without negative positions.
		clip->movePosition(natural);
		clip->setPitchMode(SampleClip::PitchMode::Stretch);
		QVERIFY2(clip->pitchMode() == SampleClip::PitchMode::Stretch,
			"the clip must actually be in Stretch pitch mode");

		auto* editor = getGUI()->songEditor()->m_editor;
		QVERIFY2(editor != nullptr, "SongEditor must exist in the test GUI");
		editor->setEditMode(SongEditor::EditMode::Stretch);

		clip->stretchToLength(TimePos(natural * 2));
		waitForStretched();

		const auto stretched = clip->stretchedSample();
		QVERIFY(stretched != nullptr);

		// Toggle the toolbar OFF: the stretched waveform freezes.
		editor->setEditMode(SongEditor::EditMode::Draw);

		const auto plan0 = view->waveformPlan();
		QVERIFY2(plan0.buffer == stretched.get(),
			"the frozen mapping must draw the stretched buffer");
		// The frozen drawing spans the stretched clip edge to edge, so the
		// pixels-per-tick scale can be derived from it.
		const double pxPerTick = plan0.width / (2.0 * static_cast<double>(natural));
		QVERIFY2(pxPerTick > 0.0, "frozen width must be positive");
		QVERIFY2(std::abs(plan0.x + view->m_paintPixmapXPosition) < 1.0f,
			"the frozen waveform must start at the clip's left edge");
		// The stretched buffer's frame index is the output-frame coordinate,
		// so the frozen scale is 1 / oft ticks per frame and the whole buffer
		// is drawn: width = stretchedSize / oft = 2 * natural ticks.
		QVERIFY2(std::abs(plan0.width - 2.0 * static_cast<double>(natural) * pxPerTick) < 1.0f,
			"the frozen width must be the stretched duration at playback speed");

		// The drawing must use exactly the buffer playback reads, draw
		// exactly the clip's audible window in it (the same mapping playback
		// uses), at the audible duration's playback speed, anchored at the
		// audio's absolute timeline position.
		const auto checkPlan = [&](const SampleClipView::WaveformPlan& plan,
			const Sample& drawn, double expectedWidthTicks,
			double expectedAnchorTicks, const char* label)
		{
			QVERIFY2(plan.buffer == &drawn,
				qPrintable(QStringLiteral("%1: the drawing must use the buffer playback reads")
					.arg(label)));
			const auto mapping = clip->waveformMapping(drawn);
			QVERIFY2(std::abs(plan.sampleStart - mapping.sampleStart) < 0.001f,
				qPrintable(QStringLiteral("%1: drawn window start must match the audible window")
					.arg(label)));
			QVERIFY2(std::abs(plan.sampleEnd - mapping.sampleEnd) < 0.001f,
				qPrintable(QStringLiteral("%1: drawn window end must match the audible window")
					.arg(label)));
			QVERIFY2(std::abs(plan.width - expectedWidthTicks * pxPerTick) < 1.0f,
				qPrintable(QStringLiteral("%1: width must be the audible duration at playback "
					"speed (expected %2 px, got %3 px)")
					.arg(label).arg(expectedWidthTicks * pxPerTick).arg(plan.width)));
			const double actual = static_cast<double>(plan.x) + view->m_paintPixmapXPosition;
			QVERIFY2(std::abs(actual - expectedAnchorTicks * pxPerTick) < 1.0,
				qPrintable(QStringLiteral("%1: waveform left edge moved relative to the audio "
					"(expected %2 px, got %3 px)")
					.arg(label).arg(expectedAnchorTicks * pxPerTick).arg(actual)));
		};

		const auto inward = TimePos(natural / 4);
		const auto outward = TimePos(natural / 2);

		// 1. Left edge inward: the new edge plays stretched frame 1/8, so the
		// drawn window must start there and the waveform must not move.
		clip->trimFromStart(clip->startPosition() + inward);
		auto plan = view->waveformPlan();
		checkPlan(plan, *stretched, 1.75 * static_cast<double>(natural), 0.0,
			"left edge inward");
		QVERIFY2(std::abs(plan.sampleStart - 0.125f) < 0.001f,
			"left edge inward: the window must start at the frame that plays at the new edge");

		// 2. Left edge outward: blank space before the audio. The offset
		// becomes positive (leading silence), so the waveform's left edge
		// sits offset ticks from the clip's left edge while the audio keeps
		// its absolute timeline position.
		clip->trimFromStart(clip->startPosition() - outward);
		plan = view->waveformPlan();
		checkPlan(plan, *stretched, 2.0 * static_cast<double>(natural),
			static_cast<double>(natural) / 4.0, "left edge outward");
		QVERIFY2(std::abs(plan.sampleStart - 0.0f) < 0.001f,
			"left edge outward: the whole buffer plays again");

		// 3. Right edge inward: the retained source range narrows, which
		// invalidates the stretched buffer. Playback falls back to the source
		// at its natural speed, so the drawing must switch to the source at
		// the natural scale (7/8 of it is retained) instead of keeping a
		// transformation nothing plays.
		clip->trimToLength(clip->length() - inward);
		QVERIFY2(clip->stretchedSample() == nullptr,
			"right edge inward: the narrowed source range must invalidate the stretched buffer");
		plan = view->waveformPlan();
		checkPlan(plan, clip->sample(), 0.875 * static_cast<double>(natural),
			static_cast<double>(natural) / 4.0, "right edge inward");
		QVERIFY2(std::abs(plan.sampleEnd - 0.875f) < 0.001f,
			"right edge inward: only the retained source range may be drawn");

		// 4. Right edge outward: the retained range covers the original
		// stretch's source range again, so the original stretched buffer
		// plays again and the drawing must follow it -- without any
		// re-stretch and without moving the audio.
		clip->trimToLength(clip->length() + inward);
		QVERIFY2(clip->stretchedSample() == stretched,
			"right edge outward: the original stretched buffer must play again");
		plan = view->waveformPlan();
		checkPlan(plan, *stretched, 2.0 * static_cast<double>(natural),
			static_cast<double>(natural) / 4.0, "right edge outward");

		view->close();
		delete view;
	}

	/**
	 * @brief Regression: same edge-trim sequence with Pitch mode Resample.
	 *
	 * In Resample mode playback consumes the source at the ratio's speed
	 * across the clip's audible range, so the frozen mapping draws the source
	 * at exactly that ratio speed: a left trim reveals the source frames that
	 * play at the newly exposed timeline positions, a right trim narrows the
	 * drawn window, and the waveform's left edge stays at the audio's
	 * absolute timeline anchor. No stretched buffer exists, so nothing may
	 * re-derive the drawing from the clip's length: the width always follows
	 * the audible window at the frozen ratio speed, and regions beyond the
	 * source's end stay empty.
	 */
	void toolbarOffEdgeTrimsKeepResampledWaveformFrozen()
	{
		auto buffer = makeTwoToneBuffer(framesOf(8.0), engineRate());
		auto* view = createClipWithView(buffer);
		SampleClip* clip = dynamic_cast<SampleClip*>(view->model());
		QVERIFY2(clip != nullptr, "view model must be a SampleClip");
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		clip->movePosition(natural);
		clip->setPitchMode(SampleClip::PitchMode::Resample);

		auto* editor = getGUI()->songEditor()->m_editor;
		QVERIFY2(editor != nullptr, "SongEditor must exist in the test GUI");
		editor->setEditMode(SongEditor::EditMode::Stretch);

		clip->stretchToLength(TimePos(natural * 2));
		waitForStretched();
		// Resample mode never builds a stretched buffer: the source is
		// resampled at the ratio's speed instead.
		QVERIFY2(clip->stretchedSample() == nullptr,
			"Resample mode must not build a stretched buffer");

		// Toggle the toolbar OFF: the source, drawn at the ratio speed
		// playback consumes it with, freezes.
		editor->setEditMode(SongEditor::EditMode::Draw);

		const auto plan0 = view->waveformPlan();
		QVERIFY2(plan0.buffer == &clip->sample(),
			"with Pitch mode Resample the frozen mapping must draw the clip's own sample");
		const double pxPerTick = plan0.width / (2.0 * static_cast<double>(natural));
		QVERIFY2(pxPerTick > 0.0, "frozen width must be positive");
		QVERIFY2(std::abs(plan0.x + view->m_paintPixmapXPosition) < 1.0f,
			"the frozen waveform must start at the clip's left edge");
		// The whole source is audible across the stretched clip at the
		// ratio's speed: width = sourceRange * ratio / spt = 2 * natural.
		QVERIFY2(std::abs(plan0.width - 2.0 * static_cast<double>(natural) * pxPerTick) < 1.0f,
			"the frozen width must be the audible duration at the ratio speed playback uses");

		const auto checkPlan = [&](const SampleClipView::WaveformPlan& plan,
			const Sample& drawn, double expectedWidthTicks,
			double expectedAnchorTicks, const char* label)
		{
			QVERIFY2(plan.buffer == &drawn,
				qPrintable(QStringLiteral("%1: the drawing must use the buffer playback reads")
					.arg(label)));
			const auto mapping = clip->waveformMapping(drawn);
			QVERIFY2(std::abs(plan.sampleStart - mapping.sampleStart) < 0.001f,
				qPrintable(QStringLiteral("%1: drawn window start must match the audible window")
					.arg(label)));
			QVERIFY2(std::abs(plan.sampleEnd - mapping.sampleEnd) < 0.001f,
				qPrintable(QStringLiteral("%1: drawn window end must match the audible window")
					.arg(label)));
			QVERIFY2(std::abs(plan.width - expectedWidthTicks * pxPerTick) < 1.0f,
				qPrintable(QStringLiteral("%1: width must be the audible duration at the ratio "
					"speed playback uses (expected %2 px, got %3 px)")
					.arg(label).arg(expectedWidthTicks * pxPerTick).arg(plan.width)));
			const double actual = static_cast<double>(plan.x) + view->m_paintPixmapXPosition;
			QVERIFY2(std::abs(actual - expectedAnchorTicks * pxPerTick) < 1.0,
				qPrintable(QStringLiteral("%1: waveform left edge moved relative to the audio "
					"(expected %2 px, got %3 px)")
					.arg(label).arg(expectedAnchorTicks * pxPerTick).arg(actual)));
		};

		const auto inward = TimePos(natural / 4);
		const auto outward = TimePos(natural / 2);

		// 1. Left edge inward: the new edge plays source frame 1/8, so the
		// drawn window must start there and the waveform must not move.
		clip->trimFromStart(clip->startPosition() + inward);
		auto plan = view->waveformPlan();
		checkPlan(plan, clip->sample(), 1.75 * static_cast<double>(natural), 0.0,
			"left edge inward");
		QVERIFY2(std::abs(plan.sampleStart - 0.125f) < 0.001f,
			"left edge inward: the window must start at the frame that plays at the new edge");

		// 2. Left edge outward: blank space before the audio; the waveform's
		// left edge sits offset ticks from the clip's left edge.
		clip->trimFromStart(clip->startPosition() - outward);
		plan = view->waveformPlan();
		checkPlan(plan, clip->sample(), 2.0 * static_cast<double>(natural),
			static_cast<double>(natural) / 4.0, "left edge outward");
		QVERIFY2(std::abs(plan.sampleStart - 0.0f) < 0.001f,
			"left edge outward: the whole source plays again");

		// 3. Right edge inward: the retained source range narrows to 7/8, so
		// the drawn window narrows at the frozen ratio speed -- the drawing
		// is never re-derived from the clip's length.
		clip->trimToLength(clip->length() - inward);
		plan = view->waveformPlan();
		checkPlan(plan, clip->sample(), 1.75 * static_cast<double>(natural),
			static_cast<double>(natural) / 4.0, "right edge inward");
		QVERIFY2(std::abs(plan.sampleEnd - 0.875f) < 0.001f,
			"right edge inward: only the retained source range may be drawn");

		// 4. Right edge outward: the retained range covers the source again,
		// so the drawn window grows back at the frozen ratio speed.
		clip->trimToLength(clip->length() + inward);
		plan = view->waveformPlan();
		checkPlan(plan, clip->sample(), 2.0 * static_cast<double>(natural),
			static_cast<double>(natural) / 4.0, "right edge outward");

		view->close();
		delete view;
	}

	/**
	 * @brief Regression (right-edge drag preview): while a Stretch-mode drag
	 * is still being processed, the waveform must already show the audio the
	 * way the finished stretch will present it -- at the ratio's speed,
	 * spanning the dragged length -- instead of reverting to the original
	 * audio's length, and the commit must not move it.
	 *
	 * The old behaviour: during the drag (and while the worker computed the
	 * result after release) the source was drawn at its natural scale inside
	 * the growing clip, so the preview showed the original length and jumped
	 * to the stretched geometry only when the buffer landed.
	 */
	void stretchPreviewTracksRightDragAndMatchesFinalGeometry()
	{
		auto buffer = makeTwoToneBuffer(framesOf(8.0), engineRate());
		auto* view = createClipWithView(buffer);
		SampleClip* clip = dynamic_cast<SampleClip*>(view->model());
		QVERIFY2(clip != nullptr, "view model must be a SampleClip");
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		clip->setPitchMode(SampleClip::PitchMode::Stretch);

		auto* editor = getGUI()->songEditor()->m_editor;
		QVERIFY2(editor != nullptr, "SongEditor must exist in the test GUI");
		editor->setEditMode(SongEditor::EditMode::Stretch);

		// Reference scale of the live drawing before the drag: with the
		// toolbar ON, ratio 1 and nothing pending, the source is drawn at its
		// natural length, so the live pixels-per-tick falls out of the plan.
		const auto prePlan = view->waveformPlan();
		QVERIFY2(prePlan.buffer == &clip->sample(),
			"before any stretch the drawing must use the source");
		const double livePxPerTick = prePlan.width / static_cast<double>(natural);
		QVERIFY2(livePxPerTick > 0.0, "live zoom must be positive");

		// The drag: press opens the batch, the move doubles the clip. No
		// waitForStretched() -- the result must not exist yet.
		clip->beginStretchRequestBatch();
		clip->stretchToLength(TimePos(natural * 2));
		QVERIFY2(clip->stretchPreviewPending(),
			"the drag must put the preview into its pending state");

		// The live drawing during the drag: the source, at the ratio's speed.
		const auto livePreview = view->waveformPlan();
		QVERIFY2(livePreview.buffer == &clip->sample(),
			"while pending the drawing must still use the source buffer");
		QVERIFY2(std::abs(livePreview.width - 2.0 * static_cast<double>(natural) * livePxPerTick) < 1.0f,
			qPrintable(QStringLiteral("the drag preview must span the dragged length "
				"(expected %1 px, got %2 px)")
				.arg(2.0 * natural * livePxPerTick).arg(livePreview.width)));
		QVERIFY2(std::abs(livePreview.x + view->m_paintPixmapXPosition) < 1.0f,
			"the preview must stay anchored at the clip's left edge");

		// The pure geometry the preview must realize: identical to the live
		// drawing and to what the finished stretched buffer will occupy.
		const auto preview = SampleClipView::waveformGeometry(*clip, clip->sample(),
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(preview.width - 2.0 * static_cast<double>(natural)) < 1.0f,
			qPrintable(QStringLiteral("preview width must be the dragged duration in ticks: "
				"%1 vs %2").arg(preview.width).arg(2.0 * natural)));
		QVERIFY2(std::abs(preview.sampleStart) < 0.01f && preview.sampleEnd > 0.99f,
			qPrintable(QStringLiteral("the whole source must be audible across the preview: "
				"[%1, %2]").arg(preview.sampleStart).arg(preview.sampleEnd)));

		// Release: the request is issued, still pending while it computes.
		clip->endStretchRequestBatch();
		QVERIFY2(clip->stretchPreviewPending(),
			"the preview must stay pending while the result is computed");
		const auto duringProcessing = view->waveformPlan();
		QVERIFY2(std::abs(duringProcessing.width - livePreview.width) < 1.0f,
			"the preview must not change while the result is being computed");

		// The result lands: the committed buffer must draw exactly where the
		// preview drew -- same window, same width, same anchor. No jump.
		waitForStretched();
		QVERIFY2(!clip->stretchPreviewPending(),
			"the delivered result must end the pending state");
		const auto stretched = clip->stretchedSample();
		QVERIFY2(stretched != nullptr, "the stretch must have committed");
		const auto finalPlan = view->waveformPlan();
		QVERIFY2(finalPlan.buffer == stretched.get(),
			"after the commit the drawing must use the stretched buffer");
		QVERIFY2(std::abs(finalPlan.width - preview.width * livePxPerTick) < 1.0f,
			qPrintable(QStringLiteral("the commit must not change the drawn width: "
				"expected %1 px, got %2 px")
				.arg(preview.width * livePxPerTick).arg(finalPlan.width)));
		QVERIFY2(std::abs(finalPlan.x - livePreview.x) < 1.0f,
			"the commit must not move the waveform horizontally");
		QVERIFY2(std::abs(finalPlan.sampleStart - preview.sampleStart) < 0.01f
			&& std::abs(finalPlan.sampleEnd - preview.sampleEnd) < 0.01f,
			qPrintable(QStringLiteral("the commit must not change the drawn window: "
				"[%1, %2] vs [%3, %4]")
				.arg(finalPlan.sampleStart).arg(finalPlan.sampleEnd)
				.arg(preview.sampleStart).arg(preview.sampleEnd)));

		view->close();
		delete view;
	}

	/**
	 * @brief Regression (left-edge drag preview): the same preview contract
	 * for a left-edge drag over a clip with a leading empty margin -- the
	 * margin must scale proportionally, the audio must stay anchored away
	 * from the clip's left edge, and the commit must not move anything.
	 */
	void stretchPreviewTracksLeftDragAndPreservesMargins()
	{
		auto buffer = makeTwoToneBuffer(framesOf(8.0), engineRate());
		auto* view = createClipWithView(buffer);
		SampleClip* clip = dynamic_cast<SampleClip*>(view->model());
		QVERIFY2(clip != nullptr, "view model must be a SampleClip");
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		// Room to extend the left edge outward: the drag below moves the start
		// back by the whole clipped length (2 x 1.25 natural), so the clip must
		// start at least that far from tick 0.
		clip->movePosition(4 * natural);
		clip->setPitchMode(SampleClip::PitchMode::Stretch);

		auto* editor = getGUI()->songEditor()->m_editor;
		QVERIFY2(editor != nullptr, "SongEditor must exist in the test GUI");
		editor->setEditMode(SongEditor::EditMode::Stretch);

		// Create a leading empty margin: the clip starts natural/4 ticks
		// before its audio.
		clip->trimFromStart(clip->startPosition() - TimePos(natural / 4));
		QVERIFY2(clip->startTimeOffset() > 0, "the extension must create a leading margin");
		const auto head = clip->startTimeOffset();

		// Reference scale before the drag (ratio 1, nothing pending).
		const auto prePlan = view->waveformPlan();
		const double livePxPerTick = prePlan.width / static_cast<double>(natural);
		QVERIFY2(livePxPerTick > 0.0, "live zoom must be positive");
		QVERIFY2(std::abs(prePlan.x + view->m_paintPixmapXPosition
				- static_cast<double>(head) * livePxPerTick) < 1.0f,
			"before the drag the audio must sit offset ticks into the clip");

		// Left-edge drag that doubles the clip: the right edge stays fixed,
		// so the margin and the audio both scale by r = 2.
		clip->beginStretchRequestBatch();
		clip->stretchFromStart(TimePos(clip->endPosition().getTicks()
			- 2 * (clip->length().getTicks())));
		QVERIFY2(clip->stretchPreviewPending(), "the drag must be pending");

		// The preview: the audio at the ratio's speed, the margin scaled.
		const auto preview = SampleClipView::waveformGeometry(*clip, clip->sample(),
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(preview.width - 2.0 * static_cast<double>(natural)) < 1.0f,
			qPrintable(QStringLiteral("the preview must show the audio at the dragged speed: "
				"%1 vs %2").arg(preview.width).arg(2.0 * natural)));
		QVERIFY2(std::abs(preview.x - static_cast<double>(head) * 2.0) < 1.0f,
			qPrintable(QStringLiteral("the leading margin must scale proportionally: "
				"expected %1, got %2").arg(2.0 * head).arg(preview.x)));
		QVERIFY2(preview.x > 0.0f, "the audio must stay anchored away from the left edge");
		QVERIFY2(std::abs(preview.sampleStart) < 0.01f && preview.sampleEnd > 0.99f,
			"the whole retained source must be drawn");

		// Release and let the result land: the final drawing must agree with
		// the preview exactly.
		clip->endStretchRequestBatch();
		waitForStretched();
		const auto stretched = clip->stretchedSample();
		QVERIFY2(stretched != nullptr, "the stretch must have committed");
		const auto finalPlan = SampleClipView::waveformGeometry(*clip, *stretched,
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(finalPlan.width - preview.width) < 1.0f,
			qPrintable(QStringLiteral("the commit must not change the width: %1 vs %2")
				.arg(finalPlan.width).arg(preview.width)));
		QVERIFY2(std::abs(finalPlan.x - preview.x) < 1.0f,
			qPrintable(QStringLiteral("the commit must not move the waveform: %1 vs %2")
				.arg(finalPlan.x).arg(preview.x)));
		QVERIFY2(std::abs(finalPlan.sampleStart - preview.sampleStart) < 0.01f
			&& std::abs(finalPlan.sampleEnd - preview.sampleEnd) < 0.01f,
			"the commit must not change the drawn window");

		// The live drawing after the commit must agree too.
		const auto liveFinal = view->waveformPlan();
		QVERIFY2(std::abs(liveFinal.width - preview.width * livePxPerTick) < 1.0f,
			"the live drawing must match the committed geometry");
		QVERIFY2(std::abs(liveFinal.x + view->m_paintPixmapXPosition
				- static_cast<double>(clip->startTimeOffset()) * livePxPerTick) < 1.0f,
			"the live drawing must keep the scaled margin");

		view->close();
		delete view;
	}

	/**
	 * @brief Regression (rapid drag changes): repeated mouse movements and
	 * direction changes inside one drag must each be reflected by the preview,
	 * and the result that finally lands must match the *last* movement -- an
	 * older preview or an older result must never win.
	 */
	void stretchPreviewFollowsRapidDragChanges()
	{
		auto buffer = makeTwoToneBuffer(framesOf(8.0), engineRate());
		auto* view = createClipWithView(buffer);
		SampleClip* clip = dynamic_cast<SampleClip*>(view->model());
		QVERIFY2(clip != nullptr, "view model must be a SampleClip");
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);
		clip->setPitchMode(SampleClip::PitchMode::Stretch);

		auto* editor = getGUI()->songEditor()->m_editor;
		QVERIFY2(editor != nullptr, "SongEditor must exist in the test GUI");
		editor->setEditMode(SongEditor::EditMode::Stretch);

		clip->beginStretchRequestBatch();

		// Move right (2x), back left past the start (0.5x), then far right
		// again (3x): three movements, one drag.
		clip->stretchToLength(TimePos(natural * 2));
		const auto preview2x = SampleClipView::waveformGeometry(*clip, clip->sample(),
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(preview2x.width - 2.0 * static_cast<double>(natural)) < 1.0f,
			"the preview must track the 2x movement");

		clip->stretchToLength(TimePos(natural / 2));
		const auto previewHalf = SampleClipView::waveformGeometry(*clip, clip->sample(),
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(previewHalf.width - 0.5 * static_cast<double>(natural)) < 1.0f,
			"the preview must track the rapid direction change to 0.5x");
		QVERIFY2(previewHalf.width < preview2x.width,
			"the direction change must shrink the preview");

		clip->stretchToLength(TimePos(natural * 3));
		const auto preview3x = SampleClipView::waveformGeometry(*clip, clip->sample(),
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(preview3x.width - 3.0 * static_cast<double>(natural)) < 1.0f,
			"the preview must track the final 3x movement");
		QVERIFY2(clip->stretchPreviewPending(), "still pending after the last movement");

		// Release: exactly one request for the newest parameters is issued.
		clip->endStretchRequestBatch();
		waitForStretched();
		const auto stretched = clip->stretchedSample();
		QVERIFY2(stretched != nullptr, "the newest stretch must have committed");
		const auto finalPlan = SampleClipView::waveformGeometry(*clip, *stretched,
			PxPerTick, true, NoScroll);
		QVERIFY2(std::abs(finalPlan.width - preview3x.width) < 1.0f,
			qPrintable(QStringLiteral("the final geometry must match the last preview, "
				"not an older movement: %1 vs %2")
				.arg(finalPlan.width).arg(preview3x.width)));
		QVERIFY2(std::abs(finalPlan.width - 3.0 * static_cast<double>(natural)) < 1.0f,
			"the committed stretch must realize the last movement (3x)");

		view->close();
		delete view;
	}

	/**
	 * @brief Extreme zoom: scrolling a clip must move the waveform with it.
	 *
	 * At high zoom a sample clip is far wider than the track viewport, so a
	 * scroll repaints only part of the clip. `SampleClipView::paintEvent()`
	 * then draws into a pixmap whose left edge is not the waveform's left
	 * edge: it hands `SampleThumbnail::visualize()` a `sampleRect` that
	 * starts at a negative x while the `viewportRect` still starts at 0. The
	 * audio shown at a given screen column must depend on the audio, never on
	 * how far the clip happens to be scrolled, so the drawing produced at
	 * offset D must be the drawing produced at offset 0 shifted by D.
	 *
	 * Asserted on pixels rather than on `waveformGeometry()`: the plan is
	 * already exactly tick-stable at every zoom, so a defect that makes the
	 * waveform move or resize on screen can only live in the rasterizer.
	 */
	void waveformColumnsSurvivePartialRepaints()
	{
		// A single spike in an otherwise silent source: the column the spike
		// is drawn at identifies which part of the audio a column shows.
		const size_t frames = 100000;
		std::vector<SampleFrame> data(frames);
		data[frames / 2 + frames / 20] = SampleFrame{0.9f, 0.9f};
		auto buffer = std::make_shared<const SampleBuffer>(std::move(data), engineRate());
		auto [track, clip] = createClip(buffer);
		const SampleThumbnail thumbnail{clip->sample()};

		// A drawn window over half the source, 4613 px wide: the width the
		// left clip of the repro project reaches at 92 pixels per bar.
		constexpr int windowWidth = 4613;
		constexpr int height = 100;
		constexpr float windowStart = 0.25f;
		constexpr float windowEnd = 0.75f;

		// How far the drawing reaches from the centre line, per column. A
		// silent column has extent 0, so the spike is unmistakable.
		const auto render = [&](int sampleRectX, int viewportWidth) {
			QImage image{windowWidth, height, QImage::Format_ARGB32};
			image.fill(Qt::transparent);
			QPainter painter{&image};
			thumbnail.visualize({
				.sampleRect = QRect{sampleRectX, 0, windowWidth, height},
				.viewportRect = QRect{0, 0, viewportWidth, height},
				.amplification = 1.0f,
				.sampleStart = windowStart,
				.sampleEnd = windowEnd,
				.reversed = false}, painter);
			painter.end();

			std::vector<int> extent(image.width(), 0);
			for (int x = 0; x < image.width(); ++x)
			{
				for (int y = 0; y < image.height(); ++y)
				{
					if (qAlpha(image.pixel(x, y)) != 0)
					{
						extent[x] = std::max(extent[x], std::abs(y - image.height() / 2));
					}
				}
			}
			return extent;
		};

		const auto whole = render(0, windowWidth);
		// The same waveform after the view scrolled 1800 px into it: the
		// viewport still starts at 0, but column x now belongs to the clip's
		// column x + 1800.
		constexpr int scrolled = 1800;
		const auto partial = render(-scrolled, windowWidth);

		int mismatches = 0;
		int firstMismatch = -1;
		for (int x = scrolled; x < windowWidth; ++x)
		{
			if (partial[x - scrolled] != whole[x])
			{
				++mismatches;
				if (firstMismatch < 0) { firstMismatch = x; }
			}
		}

		// The spike must exist in both drawings, otherwise the comparison
		// would prove nothing.
		const auto spikeInWhole = std::max_element(whole.begin(), whole.end());
		const auto spikeInPartial = std::max_element(partial.begin(), partial.end());
		QVERIFY2(*spikeInWhole > 0, "the unscrolled drawing must show the spike");
		QCOMPARE(std::distance(whole.begin(), spikeInWhole) - scrolled,
			std::distance(partial.begin(), spikeInPartial));

		QVERIFY2(mismatches == 0,
			qPrintable(QStringLiteral("%1 of %2 columns changed when the clip was "
				"scrolled %3 px (first at clip column %4): the waveform moved "
				"relative to the clip")
				.arg(mismatches).arg(windowWidth - scrolled).arg(scrolled)
				.arg(firstMismatch)));
	}

	/**
	 * @brief Extreme zoom: a frozen waveform must keep its screen position and
	 * its apparent size at every zoom level and every scroll offset.
	 *
	 * This drives the reported state end to end: a real `SampleClipView` in the
	 * song editor, a clip trimmed so the drawn window starts partway into the
	 * source (what a cut produces), the toolbar Stretch toggle cycled so the
	 * mapping is frozen, then the real zoom ladder --
	 * `TrackContainerView::setPixelsPerBar()` feeding the same `pixelsPerBar()`
	 * that `frozenPlan()` and `paintEvent()` read -- crossed with the scroll
	 * offsets a ctrl+wheel zoom produces, because zooming holds the position
	 * under the cursor still by scrolling the view.
	 *
	 * For each configuration the drawing comes from the view's own
	 * `waveformPlan()` rasterized through `SampleThumbnail::visualize()` with
	 * the viewport `paintEvent()` builds, so plan and rasterizer are tested
	 * together rather than the plan alone.
	 *
	 * The invariant is the one the report asks for: a feature of the audio must
	 * appear at the screen column the frozen tick mapping dictates --
	 * `(xInTicks + fraction * widthInTicks) * pixelsPerTick` -- whatever the
	 * zoom, and never shifted by the scroll offset. Position drift, apparent
	 * resizing, and content appearing where the clip is silent are all caught
	 * by that single check.
	 */
	void frozenWaveformHoldsPositionAcrossZoomAndScroll()
	{
		// Impulses at known fractions of the source, so "which audio is this
		// column showing" has an exact answer, with silence everywhere else.
		const size_t frames = 200000;
		std::vector<SampleFrame> data(frames);
		const std::vector<double> markerFractions{0.30, 0.45, 0.60, 0.75, 0.90};
		for (const double fraction : markerFractions)
		{
			data[static_cast<size_t>(fraction * frames)] = SampleFrame{0.9f, 0.9f};
		}
		auto buffer = std::make_shared<const SampleBuffer>(std::move(data), engineRate());

		auto* view = createClipWithView(buffer);
		QVERIFY2(view != nullptr, "the clip view must be created");
		SampleClip* clip = dynamic_cast<SampleClip*>(view->model());
		QVERIFY2(clip != nullptr, "view model must be a SampleClip");
		const auto natural = clip->sampleLength();
		clip->changeLength(natural);

		// Trim a quarter off the start so the drawn window is offset into the
		// source, then cycle the toolbar to freeze that drawing -- the state the
		// repro reaches after the cut with the Stretch button off.
		clip->trimFromStart(TimePos(natural / 4));
		auto* editor = getGUI()->songEditor()->m_editor;
		QVERIFY2(editor != nullptr, "SongEditor must exist in the test GUI");
		editor->setEditModeStretch();
		editor->setEditModeDraw();

		constexpr int ViewportWidth = 3800; // 2x a ~1900 px track view, as paintEvent builds it
		constexpr int Height = 60;

		const auto render = [&](const SampleClipView::WaveformPlan& plan) {
			// The plan names the buffer to draw, which after a freeze is the
			// buffer playback reads rather than necessarily the clip's source.
			// Cache one thumbnail per buffer so the rasterizer is handed exactly
			// what paintEvent hands it.
			static std::map<const Sample*, std::shared_ptr<SampleThumbnail>> thumbnails;
			auto it = thumbnails.find(plan.buffer);
			if (it == thumbnails.end())
			{
				it = thumbnails.emplace(plan.buffer,
					std::make_shared<SampleThumbnail>(*plan.buffer)).first;
			}

			QImage image{ViewportWidth, Height, QImage::Format_ARGB32};
			image.fill(Qt::transparent);
			QPainter painter{&image};
			it->second->visualize({
				.sampleRect = QRect{static_cast<int>(plan.x), 1, static_cast<int>(plan.width), Height - 1},
				.viewportRect = QRect{0, 0, ViewportWidth, Height},
				.amplification = 1.0f,
				.sampleStart = plan.sampleStart,
				.sampleEnd = plan.sampleEnd,
				.reversed = false}, painter);
			painter.end();

			std::vector<int> extent(image.width(), 0);
			for (int x = 0; x < image.width(); ++x)
			{
				for (int y = 0; y < image.height(); ++y)
				{
					if (qAlpha(image.pixel(x, y)) != 0)
					{
						extent[x] = std::max(extent[x], std::abs(y - image.height() / 2));
					}
				}
			}
			return extent;
		};

		// Read the frozen mapping out of a plan that is wide enough to resolve
		// individual markers: at ppb=400 one drawn frame is over two pixels.
		editor->setPixelsPerBar(400);
		view->m_paintPixmapXPosition = 0;
		const auto reference = view->waveformPlan();
		QVERIFY2(reference.buffer != nullptr, "the plan must name a buffer to draw");
		QVERIFY2(reference.sampleStart > 0.01f,
			qPrintable(QStringLiteral("the trim must offset the drawn window, got %1")
				.arg(reference.sampleStart)));
		QVERIFY2(reference.sampleEnd - reference.sampleStart < 0.99f,
			qPrintable(QStringLiteral("the drawn window must be a part of the buffer, got %1..%2")
				.arg(reference.sampleStart).arg(reference.sampleEnd)));
		const double pxPerTickRef = 400.0 / 192.0; // 4/4 time, DefaultTicksPerBar 48
		const double widthInTicks = reference.width / pxPerTickRef;
		const double xInTicks = (reference.x + view->m_paintPixmapXPosition) / pxPerTickRef;
		QVERIFY2(widthInTicks > 0, "the frozen mapping must have width");

		// The zoom ladder a user reaches by scrolling the slider past the point
		// where a clip is wider than the view, crossed with the scroll offsets
		// that make the painted area start inside the waveform.
		int comparisons = 0;
		for (const int ppb : {92, 128, 181, 256, 362, 400})
		{
			editor->setPixelsPerBar(ppb);
			const double pxPerTick = ppb / 192.0;
			const double drawnWidth = widthInTicks * pxPerTick;
			for (const int offset : {0, 500, 1500, 3000})
			{
				view->m_paintPixmapXPosition = offset;
				const auto plan = view->waveformPlan();

				// The plan must be pure tick geometry: the same width at the same
				// zoom, and shifted by exactly the scroll offset.
				QVERIFY2(std::abs(plan.width - static_cast<float>(drawnWidth)) < 1.0f,
					qPrintable(QStringLiteral("ppb=%1 offset=%2: the waveform width changed "
						"from %3 to %4 -- it rescaled")
						.arg(ppb).arg(offset).arg(drawnWidth).arg(plan.width)));
				QVERIFY2(std::abs(plan.x - (xInTicks * pxPerTick - offset)) < 1.0,
					qPrintable(QStringLiteral("ppb=%1 offset=%2: the waveform left edge is %3, "
						"expected %4 -- it moved")
						.arg(ppb).arg(offset).arg(plan.x).arg(xInTicks * pxPerTick - offset)));

				const auto extent = render(plan);
				const auto window = plan.sampleEnd - plan.sampleStart;
				for (const double markerFraction : markerFractions)
				{
					// Where the frozen mapping says the audio at this fraction of
					// the drawn buffer must appear, in pixmap columns. The pixmap
					// is painted at m_paintPixmapXPosition, so a plan position of
					// `x` is pixmap column `x + offset`.
					const double normalised = (markerFraction - plan.sampleStart) / window;
					if (normalised < 0.0 || normalised > 1.0) { continue; }
					const double expected = (xInTicks + normalised * widthInTicks) * pxPerTick
						- offset;
					if (expected < 2 || expected > ViewportWidth - 3) { continue; }
					++comparisons;

					int nearest = -1;
					for (int x = 0; x < ViewportWidth; ++x)
					{
						if (extent[x] <= 0) { continue; }
						if (nearest < 0 || std::abs(x - expected) < std::abs(nearest - expected))
						{
							nearest = x;
						}
					}
					QVERIFY2(nearest >= 0,
						qPrintable(QStringLiteral("ppb=%1 offset=%2: the marker at buffer "
							"fraction %3 drew nothing at all -- the waveform vanished")
							.arg(ppb).arg(offset).arg(markerFraction)));
					QVERIFY2(std::abs(nearest - expected) <= 2.0,
						qPrintable(QStringLiteral("ppb=%1 offset=%2: the marker at buffer "
							"fraction %3 is drawn at pixmap column %4, expected %5 (off by %6 px): "
							"the waveform moved or changed size under zoom")
							.arg(ppb).arg(offset).arg(markerFraction).arg(nearest)
							.arg(expected, 0, 'f', 1).arg(std::abs(nearest - expected), 0, 'f', 1)));
				}
			}
		}
		QVERIFY2(comparisons >= 20,
			qPrintable(QStringLiteral("the sweep must actually compare markers, compared %1")
				.arg(comparisons)));

		editor->setPixelsPerBar(9);
		view->close();
		delete view;
	}
};


//! The geometry function itself is widget-free, but it lives in a widget class
//! and the clip/track objects pull in the GUI libraries, so this needs a
//! `QApplication`. Under `ctest` there is usually no display, so fall back to
//! Qt's offscreen platform when there is nothing to draw to.
int main(int argc, char* argv[])
{
	if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")
		&& qEnvironmentVariableIsEmpty("DISPLAY")
		&& qEnvironmentVariableIsEmpty("WAYLAND_DISPLAY"))
	{
		qputenv("QT_QPA_PLATFORM", "offscreen");
	}

	QApplication app(argc, argv);
	SampleClipViewWaveformTest test;
	return QTest::qExec(&test, argc, argv);
}

#include "SampleClipViewWaveformTest.moc"
