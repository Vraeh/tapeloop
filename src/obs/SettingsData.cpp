// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Vicente Aedo <ryde1337@gmail.com>

#include "obs/SettingsData.hpp"

#include <obs.hpp>

#include <optional>
#include <string>

namespace tapeloop::obs {

namespace {

void setMedia(obs_data_t *data, const std::string &prefix, const SavedMedia &media)
{
	obs_data_set_string(data, prefix.c_str(), media.kind.c_str());
	obs_data_set_string(data, (prefix + "_file").c_str(), media.path.c_str());
	obs_data_set_int(data, (prefix + "_image_ms").c_str(), media.imageMs);
}

void setTransition(obs_data_t *data, const std::string &prefix, const SavedTransition &transition)
{
	obs_data_set_string(data, prefix.c_str(), transition.name.c_str());
	obs_data_set_int(data, (prefix + "_ms").c_str(), transition.durationMs);
}

// Settings saved before these keys existed keep the defaults of the saved structures.
void readString(obs_data_t *data, const std::string &key, std::string &value)
{
	if (obs_data_has_user_value(data, key.c_str())) {
		value = obs_data_get_string(data, key.c_str());
	}
}

void readInt(obs_data_t *data, const std::string &key, int64_t &value)
{
	if (obs_data_has_user_value(data, key.c_str())) {
		value = obs_data_get_int(data, key.c_str());
	}
}

// A value of another type, as a file edited by hand can hold, leaves the value alone.
void readBool(obs_data_t *data, const char *key, bool &value)
{
	obs_data_item_t *item = obs_data_item_byname(data, key);
	if (obs_data_item_gettype(item) == OBS_DATA_BOOLEAN) {
		value = obs_data_item_get_bool(item);
	}
	obs_data_item_release(&item);
}

void readMask(obs_data_t *data, const char *key, int64_t &value)
{
	obs_data_item_t *item = obs_data_item_byname(data, key);
	if (obs_data_item_numtype(item) == OBS_DATA_NUM_INT) {
		value = obs_data_item_get_int(item);
	}
	obs_data_item_release(&item);
}

void readMedia(obs_data_t *data, const std::string &prefix, SavedMedia &media)
{
	readString(data, prefix, media.kind);
	readString(data, prefix + "_file", media.path);
	readInt(data, prefix + "_image_ms", media.imageMs);
}

void readTransition(obs_data_t *data, const std::string &prefix, SavedTransition &transition)
{
	readString(data, prefix, transition.name);
	readInt(data, prefix + "_ms", transition.durationMs);
}

// All that loadSettings() needs to give the source chosen for the replay audio.
void readAudioChoice(obs_data_t *data, SavedSettings &saved)
{
	saved.version = obs_data_get_int(data, "version");
	saved.replayAudioSource = obs_data_get_string(data, "replay_audio_source");
	saved.replayAudioSourceName = obs_data_get_string(data, "replay_audio_source_name");
}

} // namespace

obs_data_t *createSettingsData(const SavedSettings &saved)
{
	OBSDataAutoRelease data = obs_data_create();
	obs_data_set_int(data, "version", saved.version);
	obs_data_set_int(data, "length", saved.lengthSeconds);
	obs_data_set_string(data, "resolution", saved.resolution.c_str());
	obs_data_set_int(data, "height", saved.height);
	obs_data_set_bool(data, "start_with_outputs", saved.startWithOutputs);
	obs_data_set_bool(data, "activate_offair", saved.activateOffAir);
	obs_data_set_bool(data, "force_h264", saved.forceH264);
	obs_data_set_string(data, "replay_encoder", saved.replayEncoder.c_str());
	obs_data_set_bool(data, "allow_other_adapters", saved.allowOtherAdapters);
	obs_data_set_bool(data, "show_advanced", saved.showAdvanced);
	obs_data_set_string(data, "player_place", saved.playerPlace.c_str());
	obs_data_set_string(data, "player_shows", saved.playerShows.c_str());
	obs_data_set_string(data, "player_geometry", saved.playerGeometry.c_str());
	obs_data_set_string(data, "replay_audio_source", saved.replayAudioSource.c_str());
	obs_data_set_string(data, "replay_audio_source_name", saved.replayAudioSourceName.c_str());
	obs_data_set_int(data, "buffer_memory_mib", saved.bufferMemoryMiB);
	obs_data_set_int(data, "decoded_cache_mib", saved.decodedCacheMiB);
	obs_data_set_double(data, "replay_volume_db", saved.replayVolumeDb);
	obs_data_set_bool(data, "slow_motion_audio", saved.slowMotionAudio);
	obs_data_set_bool(data, "reverse_audio", saved.reverseAudio);
	obs_data_set_int(data, "replay_tracks", saved.replayTracks);
	obs_data_set_bool(data, "replay_monitoring", saved.replayMonitoring);

	OBSDataArrayAutoRelease sources = obs_data_array_create();
	for (const SavedSource &source : saved.sources) {
		OBSDataAutoRelease entry = obs_data_create();
		obs_data_set_string(entry, "uuid", source.uuid.c_str());
		if (!source.name.empty()) {
			obs_data_set_string(entry, "name", source.name.c_str());
		}
		obs_data_set_bool(entry, "selected", source.selected);
		if (source.lengthSeconds) {
			obs_data_set_int(entry, "length", *source.lengthSeconds);
		}
		if (source.resolution) {
			obs_data_set_string(entry, "resolution", source.resolution->c_str());
		}
		if (source.height) {
			obs_data_set_int(entry, "height", *source.height);
		}
		if (source.activateOffAir) {
			obs_data_set_bool(entry, "activate_offair", *source.activateOffAir);
		}
		obs_data_array_push_back(sources, entry);
	}
	obs_data_set_array(data, "sources", sources);

	OBSDataArrayAutoRelease sequence = obs_data_array_create();
	for (const SavedSequenceEntry &place : saved.sequence) {
		OBSDataAutoRelease entry = obs_data_create();
		obs_data_set_string(entry, "uuid", place.uuid.c_str());
		if (!place.name.empty()) {
			obs_data_set_string(entry, "name", place.name.c_str());
		}
		obs_data_set_bool(entry, "shown", place.shown);
		obs_data_array_push_back(sequence, entry);
	}
	obs_data_set_array(data, "sequence", sequence);

	setMedia(data, "intro", saved.intro);
	setTransition(data, "intro_transition", saved.into);
	setMedia(data, "outro", saved.outro);
	setTransition(data, "back_transition", saved.back);
	obs_data_addref(data);
	return data;
}

SavedSettings readSettingsData(obs_data_t *data)
{
	SavedSettings saved;
	readAudioChoice(data, saved);
	saved.lengthSeconds = obs_data_get_int(data, "length");
	saved.resolution = obs_data_get_string(data, "resolution");
	saved.height = obs_data_get_int(data, "height");
	saved.startWithOutputs = obs_data_get_bool(data, "start_with_outputs");
	saved.activateOffAir = obs_data_get_bool(data, "activate_offair");
	saved.forceH264 = obs_data_get_bool(data, "force_h264");
	saved.replayEncoder = obs_data_get_string(data, "replay_encoder");
	// Settings saved before this key existed allowed other adapters.
	saved.allowOtherAdapters = !obs_data_has_user_value(data, "allow_other_adapters") ||
				   obs_data_get_bool(data, "allow_other_adapters");
	saved.showAdvanced = obs_data_get_bool(data, "show_advanced");
	saved.playerPlace = obs_data_get_string(data, "player_place");
	saved.playerShows = obs_data_get_string(data, "player_shows");
	saved.playerGeometry = obs_data_get_string(data, "player_geometry");
	saved.bufferMemoryMiB = obs_data_get_int(data, "buffer_memory_mib");
	readInt(data, "decoded_cache_mib", saved.decodedCacheMiB);
	saved.replayVolumeDb = obs_data_get_double(data, "replay_volume_db");
	saved.slowMotionAudio = obs_data_get_bool(data, "slow_motion_audio");
	saved.reverseAudio = obs_data_get_bool(data, "reverse_audio");
	readMask(data, "replay_tracks", saved.replayTracks);
	saved.replayMonitoring = obs_data_get_bool(data, "replay_monitoring");

	OBSDataArrayAutoRelease sources = obs_data_get_array(data, "sources");
	for (size_t i = 0; i < obs_data_array_count(sources); ++i) {
		OBSDataAutoRelease entry = obs_data_array_item(sources, i);
		SavedSource source;
		source.uuid = obs_data_get_string(entry, "uuid");
		source.name = obs_data_get_string(entry, "name");
		source.selected = obs_data_get_bool(entry, "selected");
		if (obs_data_has_user_value(entry, "length")) {
			source.lengthSeconds = obs_data_get_int(entry, "length");
		}
		if (obs_data_has_user_value(entry, "resolution")) {
			source.resolution = obs_data_get_string(entry, "resolution");
		}
		if (obs_data_has_user_value(entry, "height")) {
			source.height = obs_data_get_int(entry, "height");
		}
		if (obs_data_has_user_value(entry, "activate_offair")) {
			source.activateOffAir = obs_data_get_bool(entry, "activate_offair");
		}
		saved.sources.push_back(std::move(source));
	}

	// Settings saved before the list was kept have none, and every source is shown.
	OBSDataArrayAutoRelease sequence = obs_data_get_array(data, "sequence");
	for (size_t i = 0; i < obs_data_array_count(sequence); ++i) {
		OBSDataAutoRelease entry = obs_data_array_item(sequence, i);
		SavedSequenceEntry place;
		place.uuid = obs_data_get_string(entry, "uuid");
		place.name = obs_data_get_string(entry, "name");
		readBool(entry, "shown", place.shown);
		saved.sequence.push_back(std::move(place));
	}

	readMedia(data, "intro", saved.intro);
	readTransition(data, "intro_transition", saved.into);
	readMedia(data, "outro", saved.outro);
	readTransition(data, "back_transition", saved.back);
	return saved;
}

ReplayAudioSource readReplayAudio(obs_data_t *collection)
{
	OBSDataAutoRelease data = obs_data_get_obj(collection, kSettingsKey);
	SavedSettings saved;
	readAudioChoice(data, saved);
	const std::optional<BufferSettings> loaded = loadSettings(saved);
	return loaded ? loaded->replayAudio : ReplayAudioSource{};
}

} // namespace tapeloop::obs
