/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_game.h"

#include "core/io/dir_access.h"
#include "core/io/marshalls.h"
#include "core/os/os.h"
#include "servers/audio/audio_driver_dummy.h"
#include "servers/audio/audio_server.h"

#include <cmath>

// The Dummy driver normally mixes on a wall-clock thread. Switch only the
// requested game child to manual mixing, before AudioDriverManager initializes.
static bool manual_mix = false;

void RAHGameAudio::prepare_driver() {
	if (!RAHGame::argument_run_id().is_empty() && OS::get_singleton()->get_cmdline_args().find("--rah-audio")) {
		AudioDriverDummy::get_dummy_singleton()->set_use_threads(false);
		manual_mix = true;
	}
}

void RAHGameAudio::drain_stopped_playbacks() {
	AudioDriverDummy *driver = AudioDriverDummy::get_dummy_singleton();
	AudioServer *server = AudioServer::get_singleton();
	if (!driver || !server || AudioDriver::get_singleton() != driver) { return; }

	// Stopping a stream only schedules its removal on the next mix. Take the
	// Dummy driver's recursive lock so its worker cannot mix concurrently.
	// Restore threaded mode before finish() decides whether to join the worker.
	driver->lock();
	if (!manual_mix) { driver->set_use_threads(false); }
	// Any remainder is shorter than a full buffer. Request one buffer to
	// trigger exactly one fresh mix, outside the recorded WAV.
	const int frames = server->thread_get_mix_buffer_size();
	Vector<int32_t> discarded;
	discarded.resize(frames * driver->get_channels());
	driver->mix_audio(frames, discarded.ptrw());
	if (!manual_mix) { driver->set_use_threads(true); }
	driver->unlock();
	server->update();
}

bool RAHGameAudio::begin(const String &p_folder, const RAHGamePlan &p_plan) {
	AudioDriverDummy *driver = AudioDriverDummy::get_dummy_singleton();
	if (!manual_mix || AudioDriver::get_singleton() != driver || driver->get_channels() != 2) { return false; }
	rate = driver->get_mix_rate();
	fps = p_plan.physics_fps;
	// Keep the WAV inside the artifact collector's single-file limit.
	if (rate < 1 || rate > 192000 || at_frame(p_plan.frames) * 4 + 44 > 256LL * 1024 * 1024) { return false; }
	checks = p_plan.audio_checks.duplicate(true);
	for (Dictionary check : checks) {
		check["start"] = int64_t(std::round(double(check["from"]) * rate));
		check["end"] = int64_t(std::round(double(check["to"]) * rate));
		if (check["start"] == check["end"]) { return false; }
		check["peak"] = 0;
	}
	path = p_folder.path_join("audio.wav");
	if (DirAccess::create_for_path(path)->is_link(path) || FileAccess::exists(path)) { return false; }
	file = FileAccess::open(path, FileAccess::WRITE);
	if (file.is_null()) { return false; }
	// PCM16 stereo, little endian. Fill in both sizes after the last actual tick.
	return file->store_string("RIFF") && file->store_32(0) && file->store_string("WAVEfmt ") &&
			file->store_32(16) && file->store_16(1) && file->store_16(2) && file->store_32(rate) &&
			file->store_32(rate * 4) && file->store_16(4) && file->store_16(16) &&
			file->store_string("data") && file->store_32(0);
}

bool RAHGameAudio::mix(int p_frame) {
	// Round cumulative time, not each tick, even when the mix rate is not divisible by fps.
	const int64_t target = at_frame(p_frame);
	while (written < target) {
		const int count = int(MIN(target - written, int64_t(4096)));
		int32_t samples[8192] = {};
		uint8_t bytes[16384];
		AudioDriverDummy::get_dummy_singleton()->mix_audio(count, samples);
		for (int i = 0; i < count * 2; i++) {
			const int value = samples[i] >> 16;
			encode_uint16(uint16_t(value), bytes + 2 * i);
			peak = MAX(peak, Math::abs(value));
			squares += int64_t(value) * value;
		}
		for (Dictionary check : checks) {
			const int64_t start = MAX(written, int64_t(check["start"]));
			const int64_t end = MIN(written + count, int64_t(check["end"]));
			if (start >= end) { continue; }
			int level = check["peak"];
			for (int i = int(start - written) * 2; i < (end - written) * 2; i++) {
				level = MAX(level, Math::abs(samples[i] >> 16));
			}
			check["peak"] = level;
		}
		if (!file->store_buffer(bytes, count * 4)) { return false; }
		written += count;
	}
	return true;
}

bool RAHGameAudio::finish(Dictionary &r_result) {
	const uint32_t size = uint32_t(written * 4);
	file->seek(4);
	if (!file->store_32(36 + size)) { return false; }
	file->seek(40);
	if (!file->store_32(size)) { return false; }
	file.unref();
	Ref<FileAccess> saved = FileAccess::open(path, FileAccess::READ);
	if (saved.is_null() || saved->get_length() != size + 44) { return false; }
	Dictionary audio;
	audio["path"] = path;
	const String hash = FileAccess::get_sha256(path);
	if (hash.is_empty()) { return false; }
	audio["sha256"] = hash;
	audio["sample_rate"] = rate;
	audio["channels"] = 2;
	audio["sample_frames"] = written;
	audio["seconds"] = double(written) / rate;
	audio["peak"] = double(peak) / 32768;
	audio["rms"] = written ? std::sqrt(double(squares) / (written * 2)) / 32768 : 0.0;
	// -60 dBFS peak. An empty recording has no silence verdict.
	audio["silent"] = written ? Variant(peak < 33) : Variant();
	if (!checks.is_empty()) {
		bool passed = true;
		for (Dictionary check : checks) {
			const bool complete = written >= int64_t(check["end"]);
			const int level = check["peak"];
			const bool match = (level < 33) == (check["expect"] == Variant("silence"));
			check.erase("start");
			check.erase("end");
			check["peak"] = double(level) / 32768;
			check["status"] = !complete ? "incomplete" : match ? "passed" : "mismatch";
			passed &= complete && match;
		}
		audio["checks"] = checks;
		audio["passed"] = passed;
	}
	r_result["audio"] = audio;
	return true;
}
