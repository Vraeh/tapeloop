// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "core/AudioFiller.hpp"

#include "core/AudioBlock.hpp"
#include "core/AudioRun.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <new>
#include <span>

namespace tapeloop {
namespace {

using Again = AudioFill::Again;
using Problem = AudioFill::Problem;

// Those that AudioTimeline plays.
constexpr int32_t kNormalRate = 1000;
constexpr int32_t kMinAudibleRate = 250;

// A piece has 40 packets of AAC at the highest rate, and few more where runs start. A file can
// have any number.
constexpr size_t kMaxPacketsPerPiece = 256;

// The window takes silence of one frame for rounding, and would never get past it.
constexpr int64_t kMinPieceFrames = 2;

// What a piece in reverse needs at each side is what a fade reaches, and a few frames for the
// rounding of where the runs start.
constexpr int64_t kRoundingFrames = 3;

// How much of it is turned around at a time, on the stack.
constexpr size_t kTurnedFrames = 256;

// The search for a format takes longer steps in a long clip, so that it ends.
constexpr int64_t kMaxSearchSteps = 4096;

// Whether the timeline could play the audio of the clip, now or as soon as it is not paused.
bool canPlay(const AudioTick &tick) noexcept
{
	return tick.withAudio && !tick.scrubbing &&
	       (tick.rate == kNormalRate ||
		(tick.slowMotion && tick.rate >= kMinAudibleRate && tick.rate < kNormalRate));
}

int64_t framesAt(Nanoseconds time, uint32_t sampleRate) noexcept
{
	return rescale(time.count(), kNanosecondTimebase, {1, static_cast<int32_t>(sampleRate)});
}

Nanoseconds timeOf(int64_t frame, uint32_t sampleRate) noexcept
{
	return Nanoseconds{rescale(frame, {1, static_cast<int32_t>(sampleRate)}, kNanosecondTimebase)};
}

int64_t clipFramesOf(const AudioTick &tick, uint32_t sampleRate) noexcept
{
	return std::max(framesAt(saturatingSub(tick.clipEnd, tick.clipStart), sampleRate), int64_t{0});
}

Nanoseconds mirroredTime(const AudioTick &tick, Nanoseconds time) noexcept
{
	return saturatingAdd(tick.clipStart, saturatingSub(tick.clipEnd, time));
}

PcmFormat pcmFormatOf(const AudioFormat &format) noexcept
{
	return {format.sampleRate, format.channels, format.layout};
}

// Goes through the packets of a slice that are heard, in the order they are decoded.
class HeardPackets {
public:
	explicit HeardPackets(const AudioSlice &slice) noexcept : packets_(slice.packets), blocks_(slice.blocks) {}

	// From when the next one is heard: the start of its run, if that is later. Its time does not
	// tell its run, because a run that replaces another can have packets at the same times.
	std::optional<Nanoseconds> next() noexcept
	{
		while (packet_ < packets_.size()) {
			const EncodedAudioPacket &packet = packets_[packet_++];
			while (block_ < blocks_.size() && !isAt(packet)) {
				if (++record_ >= blocks_[block_]->packets().size()) {
					++block_;
					record_ = 0;
				}
			}
			if (block_ < blocks_.size() && !packet.preroll) {
				return std::max(packet.time, blocks_[block_]->run().start);
			}
		}
		return std::nullopt;
	}

private:
	bool isAt(const EncodedAudioPacket &packet) const noexcept
	{
		const AudioBlock &block = *blocks_[block_];
		return block.packets()[record_].time == packet.time &&
		       block.packetData(record_).data() == packet.data.data();
	}

	std::span<const EncodedAudioPacket> packets_;
	std::span<const std::shared_ptr<const AudioBlock>> blocks_;
	size_t packet_ = 0;
	size_t block_ = 0;
	size_t record_ = 0;
};

// Whether all that is heard in a slice is in another format, from a time on.
bool isAnotherAfter(const AudioSlice &slice, const AudioFormat &format, Nanoseconds time) noexcept
{
	return !slice.empty() && slice.run()->format != format && HeardPackets(slice).next() >= time;
}

// Gives the window what is heard in the frames of a piece, which it has room for.
class Piece final : public DecodedAudioSink {
public:
	Piece(AudioWindow &window, const AudioSlice &slice, Nanoseconds clipStart, int64_t first, int64_t last) noexcept
		: window_(window),
		  packets_(slice),
		  sampleRate_(slice.run()->format.sampleRate),
		  clipStart_(clipStart),
		  first_(first),
		  last_(last)
	{
		// What a run took the place of is not heard again where a piece starts. But the window
		// fades between two runs only if it sees more than the frame that it takes for rounding
		// of both: with a run that starts with the piece the one before stays, and one that
		// starts with the last frame is left to the next piece.
		HeardPackets packets(slice);
		while (const std::optional<Nanoseconds> heard = packets.next()) {
			const int64_t frame = frameAt(*heard);
			if (frame < first - 1) {
				from_ = *heard;
			}
			if (frame == last - 1 && last - first > kMinPieceFrames) {
				last_ = frame;
			}
		}
	}

	// Up to where the window has been told all there is.
	int64_t last() const noexcept { return last_; }

	void take(const DecodedAudio &audio) noexcept override
	{
		const std::optional<Nanoseconds> heard = packets_.next();
		if (!heard || *heard < from_) {
			return;
		}
		const int64_t packetStart = frameAt(audio.time);
		const int64_t begin = std::max(frameAt(*heard), first_);
		const int64_t end = std::min(packetStart + audio.frames, last_);
		if (begin >= end) {
			return;
		}
		const auto skipped = static_cast<size_t>(begin - packetStart);
		std::array<const float *, kMaxPcmChannels> planes{};
		for (size_t channel = 0; channel < std::min(audio.planes.size(), planes.size()); ++channel) {
			planes[channel] = std::span(audio.planes[channel], audio.frames).subspan(skipped).data();
		}
		window_.write(begin, static_cast<size_t>(end - begin), planes.data());
	}

private:
	int64_t frameAt(Nanoseconds time) const noexcept
	{
		return framesAt(saturatingSub(time, clipStart_), sampleRate_);
	}

	AudioWindow &window_;
	HeardPackets packets_;
	const uint32_t sampleRate_;
	const Nanoseconds clipStart_;
	const int64_t first_;
	int64_t last_;
	Nanoseconds from_ = Nanoseconds::min();
};

} // namespace

AudioFiller::AudioFiller(AudioWindow &window, AudioWindow &turned, GopSource &source, AudioDecoder &decoder,
			 uint64_t shown, AudioFillerConfig config) noexcept
	: window_(window),
	  turned_(turned),
	  source_(source),
	  decoder_(decoder),
	  shown_(shown),
	  config_{std::max(config.ahead, kPiece), config.clock}
{
}

bool AudioFiller::hasWork(const AudioTick &tick, FrameRange covered, Nanoseconds ahead) noexcept
{
	if (!canPlay(tick)) {
		return false;
	}
	if (!tick.pcm) {
		return true;
	}
	const uint32_t sampleRate = tick.pcm->format().sampleRate;
	return covered.end < clipFramesOf(tick, sampleRate) &&
	       covered.end + framesAt(kPiece, sampleRate) <=
		       framesNeeded(tick, sampleRate).begin + framesAt(std::max(ahead, kPiece), sampleRate);
}

AudioFill AudioFiller::work() noexcept
{
	const std::optional<AudioTick> tick = window_.lastTick();
	if (withoutAudio_) {
		return {.again = Again::Never};
	}
	if (!tick || tick->shown != shown_ || !canPlay(*tick)) {
		return {.again = Again::AfterTick};
	}
	return format_ ? fillPiece(*tick) : findFormat(*tick);
}

// One read does not tell a clip without audio from one whose audio starts later, and one of
// the whole clip would read it all, so it goes a piece at a time. Where there is no audio that
// costs next to nothing.
AudioFill AudioFiller::findFormat(const AudioTick &tick) noexcept
{
	// It begins again from a playhead that goes where it has not been, which need not wait for
	// what is unavailable elsewhere.
	const Nanoseconds place = std::max(tick.position, tick.clipStart);
	if (!search_ || search_->reversed != tick.reversed || !search_->hasBeen(place)) {
		search_ = Search{tick.reversed, place, place};
	}
	if (!search_->wrapped && search_->next >= tick.clipEnd) {
		search_->next = tick.clipStart;
		search_->wrapped = true;
	}
	const Nanoseconds end = search_->wrapped ? std::min(search_->began, tick.clipEnd) : tick.clipEnd;
	if (search_->next >= end) {
		withoutAudio_ = true;
		return {.again = Again::Never};
	}
	const Nanoseconds step = std::max(saturatingSub(tick.clipEnd, tick.clipStart) / kMaxSearchSteps, kPiece);
	const Nanoseconds next = std::min(saturatingAdd(search_->next, step), end);
	const Span span = tick.reversed ? Span{mirroredTime(tick, next), mirroredTime(tick, search_->next)}
					: Span{search_->next, next};

	const Nanoseconds before = config_.clock();
	if (const std::optional<AudioFill> pause = paused(span, before)) {
		return *pause;
	}
	const AudioRead read = source_.readAudio(span.from, span.to);
	if (read.unavailable) {
		return retryLater(span, before, Problem::Unavailable, read.reason);
	}
	if (read.slice.empty()) {
		search_->next = next;
		return {.problem = read.damaged ? Problem::Damaged : Problem::None, .reason = read.reason};
	}
	const AudioFormat &format = read.slice.run()->format;
	try {
		if (!window_.prepare(pcmFormatOf(format), config_.ahead)) {
			search_->next = next;
			return {.problem = Problem::Unsupported,
				.reason = "its audio is in a format that is not played"};
		}
	} catch (const std::bad_alloc &) {
		return retryLater(span, before, Problem::OutOfMemory, "out of memory");
	}
	format_ = format;
	return {};
}

AudioFill AudioFiller::fillPiece(const AudioTick &tick) noexcept
{
	if (window_.follow(shown_) == AudioWindow::Follow::Elsewhere) {
		return {.again = Again::AfterTick};
	}
	const uint32_t sampleRate = format_->sampleRate;
	const int64_t clipFrames = clipFramesOf(tick, sampleRate);
	const int64_t first = window_.next();
	int64_t last = std::min(first + std::max(framesAt(kPiece, sampleRate), kMinPieceFrames), clipFrames);
	if (first >= last || window_.room() < last - first) {
		return {.again = Again::AfterTick};
	}
	// The frames of the clip that it comes from. In reverse the fades around them count too.
	const bool reversed = window_.reversed();
	const int64_t around = window_.fadeFrames() + kRoundingFrames;
	FrameRange heard = reversed ? FrameRange{std::max(clipFrames - last - around, int64_t{0}),
						 std::min(clipFrames - first + around, clipFrames)}
				    : FrameRange{first, last};
	const Span span{saturatingAdd(tick.clipStart, timeOf(heard.begin, sampleRate)),
			heard.end == clipFrames ? tick.clipEnd
						: saturatingAdd(tick.clipStart, timeOf(heard.end, sampleRate))};

	const Nanoseconds before = config_.clock();
	if (const std::optional<AudioFill> pause = paused(span, before)) {
		return *pause;
	}
	if (reversed) {
		try {
			turned_.prepare(pcmFormatOf(*format_), kPiece);
		} catch (const std::bad_alloc &) {
			return retryLater(span, before, Problem::OutOfMemory, "out of memory");
		}
	}
	AudioRead read = source_.readAudio(span.from, span.to);
	const Nanoseconds pieceEnd = saturatingAdd(tick.clipStart, timeOf(clipFrames - first, sampleRate));
	int64_t audioEnd = clipFrames;
	if (reversed && isAnotherAfter(read.slice, *format_, pieceEnd)) {
		// A slice has only the last format in it, and the piece can have audio before that. It
		// fades in the window, which has silence where the other one is. With two changes this
		// close, what is before the first is lost too, and the audio beside it has no fade.
		heard.end = clipFrames - first;
		audioEnd = heard.end;
		read = source_.readAudio(span.from, pieceEnd);
	}
	if (read.unavailable) {
		return retryLater(span, before, Problem::Unavailable, read.reason);
	}
	AudioFill fill{.problem = read.damaged ? Problem::Damaged : Problem::None, .reason = read.reason};
	const AudioSlice &slice = read.slice;
	if (slice.packets.size() > kMaxPacketsPerPiece) {
		fill = {.problem = Problem::Damaged, .reason = "it has too many packets of audio"};
	} else if (!slice.empty() && slice.run()->format != *format_) {
		fill = {.problem = Problem::Unsupported, .reason = "the format of its audio changes"};
	} else if (!slice.empty()) {
		if (reversed) {
			turned_.startOver(shown_, false, heard.begin, audioEnd);
			if (heard.begin > 0) {
				// Or a run that starts with the next frame would be taken for one that starts
				// here, and be a frame early in all of the piece.
				turned_.silence(heard.begin + kMinPieceFrames);
			}
		}
		Piece piece(reversed ? turned_ : window_, slice, tick.clipStart, heard.begin, heard.end);
		switch (decoder_.decode(slice, piece)) {
		case AudioDecodeStatus::Ok:
			if (reversed) {
				turned_.silence(piece.last());
			}
			if (reversed && heard.end == audioEnd) {
				turned_.finish();
			}
			break;
		case AudioDecodeStatus::OutOfMemory:
			return retryLater(span, before, Problem::OutOfMemory, "out of memory");
		case AudioDecodeStatus::InvalidData:
			fill = {.problem = Problem::Damaged, .reason = "its audio does not decode"};
			break;
		case AudioDecodeStatus::Unsupported:
			fill = {.problem = Problem::Unsupported, .reason = "its audio cannot be decoded here"};
			break;
		}
		if (reversed) {
			// Two reads can find different ends of what is damaged between them, so this
			// piece does not go on from the one before.
			const int64_t apart = read.damaged ? kMinPieceFrames : 0;
			giveTurned({first + apart, last}, clipFrames);
		} else {
			last = piece.last();
		}
	}
	window_.silence(last);
	if (last == clipFrames) {
		window_.finish();
	}
	return fill;
}

// What the other window does not cover, after a packet that did not decode, is silence.
void AudioFiller::giveTurned(FrameRange piece, int64_t clipFrames) noexcept
{
	AudioWindow::Reading reading(turned_, {.shown = shown_});
	piece.begin = std::max(piece.begin, clipFrames - reading.covered().end);

	std::array<std::array<float, kTurnedFrames>, kMaxPcmChannels> samples{};
	std::array<float *, kMaxPcmChannels> planes{};
	std::ranges::transform(samples, planes.begin(), [](auto &plane) { return plane.data(); });
	while (piece.begin < piece.end) {
		const auto frames =
			static_cast<size_t>(std::min(piece.end - piece.begin, static_cast<int64_t>(kTurnedFrames)));
		const int64_t next = piece.begin + static_cast<int64_t>(frames);
		reading.read(clipFrames - next, frames, planes.data());
		for (auto &plane : std::span(samples).first(reading.format().channels)) {
			std::ranges::reverse(std::span(plane).first(frames));
		}
		window_.write(piece.begin, frames, planes.data());
		piece.begin = next;
	}
}

bool AudioFiller::Search::hasBeen(Nanoseconds place) const noexcept
{
	return wrapped ? place >= began || place < next : place >= began && place < next;
}

std::optional<AudioFill> AudioFiller::paused(const Span &span, Nanoseconds now) const noexcept
{
	if (!failure_) {
		return std::nullopt;
	}
	const bool same = span.from < failure_->span.to && failure_->span.from < span.to;
	const Nanoseconds at = same ? failure_->retryAt : failure_->othersAt;
	return now < at ? std::optional{AudioFill{.again = Again::At, .at = at}} : std::nullopt;
}

AudioFill AudioFiller::retryLater(const Span &span, Nanoseconds before, Problem problem, const char *reason) noexcept
{
	const Nanoseconds after = config_.clock();
	const Nanoseconds took = std::min(after - before, kMaxGopRetryInterval);
	// A playhead that goes on or jumps finds one place after another. As with the GOPs of a
	// DecodePlanner, that is about four failed reads a second at most.
	const bool anotherWaits = failure_ && before < failure_->retryAt;
	const Nanoseconds others = anotherWaits ? std::max(took, 2 * kGopRetryInterval) : took;
	const Nanoseconds pause = std::max(others, std::clamp(4 * took, kGopRetryInterval, kMaxGopRetryInterval));
	failure_ = Failure{span, after + pause, after + others};
	return {.again = Again::At, .at = after + pause, .problem = problem, .reason = reason};
}

} // namespace tapeloop
