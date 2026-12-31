/**************************************************************************/
/*  rah_transaction_store.h                                               */
/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/variant/dictionary.h"

// Files, not editor undo objects, are the durable transaction boundary.
class RAHTransactionStore {
	friend struct RAHTransactionStoreTestAccess;
	struct Stamp {
		uint64_t size = 0;
		uint64_t mtime = 0;
		String hash;
	};
	String directory;
	HashMap<String, Stamp> stamps;
	uint64_t last_scan_time = 0;
	Dictionary manifest;
	Array log;
	bool initialized = false;
	bool log_needs_repair = false;
	Error _scan(const String &p_directory, Dictionary &r_manifest, bool p_force);
	Error _write_manifest(const Dictionary &p_manifest);
	static Dictionary _manifest_record(const Dictionary &p_manifest, int64_t p_id);
	Error _truncate_log(uint64_t p_size);
	static Error _store_path(const String &p_path);
	static Error _write_bytes(const String &p_path, const Vector<uint8_t> &p_bytes);
	static Error _write_json(const String &p_path, const Dictionary &p_value);
	static Error _restore_path(const String &p_path, bool p_remove_target_link);

public:
	Error open(const String &p_directory);
	Error scan(Dictionary &r_manifest, bool p_force = false);
	// Drops the cached size and time stamp of a path, so the next scan hashes its bytes. A file renamed
	// over another of the same size and time carries the replaced file's stamp.
	void forget(const String &p_path) { stamps.erase(p_path); }
	// The same for every path under a folder (given with its trailing slash): a folder moved or deleted
	// leaves the stamps of its files behind, and a file arriving at one of those paths could match them.
	void forget_under(const String &p_folder) {
		Vector<String> gone;
		for (const KeyValue<String, Stamp> &entry : stamps) {
			if (entry.key.begins_with(p_folder)) {
				gone.push_back(entry.key);
			}
		}
		for (const String &path : gone) {
			stamps.erase(path);
		}
	}
	Error detect_drift(Dictionary &r_current);
	Error begin(const String &p_tool, Dictionary &r_before);
	Error complete(const Dictionary &p_manifest);
	Vector<uint8_t> blob(const String &p_hash) const;
	static Array diff(const Dictionary &p_before, const Dictionary &p_after);
	// Parsed UIDs and global script names are immutable for one revert. Paths and ambiguity are
	// specific to the files available at a single selected write.
	struct RestoreLookup {
		HashMap<String, Variant> &parsed;
		const Dictionary &earlier;
		Dictionary paths;
		Dictionary earlier_paths;
		Dictionary surviving_names;
		HashSet<String> required_earlier;
		bool indexed_uids = false;
		bool indexed_names = false;
		Dictionary script_writes;
		Dictionary script_deletions;

		Variant resolve(const Variant &p_id);
		Variant resolve_type(const StringName &p_name, int p_written);
	};
	Error collect_dependencies(const String &p_path, const Dictionary &p_versions, Array &r_edges, const Dictionary *p_current = nullptr, RestoreLookup *p_restore = nullptr) const;
	Error removed_dependencies(const Dictionary &p_desired, const Dictionary &p_current, const HashSet<int> &p_selected, HashMap<String, int> &r_removed, HashMap<String, Variant> &r_parsed) const;
	Error restore(const Array &p_changes, bool p_before = true);
	Error accept(const String &p_tool, const Dictionary &p_arguments, const Dictionary &p_after, const Array &p_changes, const Variant &p_reverts, Dictionary &r_transaction);
	const Dictionary &get_manifest() const { return manifest; }
	const Array &get_log() const { return log; }
	bool is_open() const { return !directory.is_empty(); }
};
