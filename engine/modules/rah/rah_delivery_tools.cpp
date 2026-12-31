/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#include "rah_export_tools.h"

#include "rah_read_support.h"
#include "rah_registry.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/image.h"
#include "core/os/os.h"
#include "editor/file_system/editor_file_system.h"
#include "modules/zip/zip_packer.h"
#include "modules/zip/zip_reader.h"

#ifdef WINDOWS_ENABLED
#include <windows.h>
#endif

using Read = RAHReadSupport;

namespace {
bool excluded(const String &p_name) {
	const String lower = p_name.to_lower();
	const String extension = lower.get_extension();
	static const char *const names[] = { ".godot", ".git", ".svn", ".hg", ".rah", ".ssh", ".aws", ".gnupg",
		"export_credentials.cfg", "credentials.json", "credentials.cfg", "secrets.json", "secrets.cfg", ".env",
		".netrc", ".npmrc", ".pypirc", ".git-credentials", ".credentials", ".secrets", "id_rsa", "id_ed25519", "id_ecdsa" };
	for (const char *name : names) {
		if (lower == name) { return true; }
	}
	if (lower.begins_with(".env.") || lower.begins_with(".secrets.")) { return true; }
	for (const char *ext : { "key", "pem", "p12", "pfx", "keystore", "jks", "p8", "mobileprovision" }) {
		if (extension == ext) { return true; }
	}
	return false;
}

bool safe_segment(const String &p_name) {
	if (!p_name.is_valid_filename() || p_name.ends_with(".")) { return false; }
	const String stem = p_name.get_slice(".", 0).strip_edges().to_upper();
	return stem != "CON" && stem != "PRN" && stem != "AUX" && stem != "NUL" &&
			!(stem.length() == 4 && (stem.begins_with("COM") || stem.begins_with("LPT")) && stem.right(1).is_valid_int());
}

bool plain_file(const String &p_path) {
#ifdef WINDOWS_ENABLED
	HANDLE h = CreateFileW((LPCWSTR)p_path.utf16().get_data(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (h == INVALID_HANDLE_VALUE) { return false; }
	BY_HANDLE_FILE_INFORMATION info{};
	const bool ok = GetFileInformationByHandle(h, &info) && info.nNumberOfLinks == 1 &&
			!(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
	CloseHandle(h);
	return ok;
#else
	return FileAccess::exists(p_path);
#endif
}

Dictionary scan(const String &p_root, Dictionary &r_files, int &r_excluded) {
	if (!RAHExportTools::first_link_component(p_root).is_empty()) {
		return Read::error("containment", "linked delivery source");
	}
	Vector<String> dirs;
	dirs.push_back(String());
	int budget = 20000;
	uint64_t bytes = 0;
	while (!dirs.is_empty()) {
		const String prefix = dirs[dirs.size() - 1];
		dirs.resize(dirs.size() - 1);
		Ref<DirAccess> dir = DirAccess::open(p_root.path_join(prefix));
		if (dir.is_null() || dir->list_dir_begin() != OK) { return Read::error("not_found", "cannot read delivery source"); }
		for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
			if (name == "." || name == "..") { continue; }
			if (--budget < 0) { return Read::error("limit", "too many project entries"); }
			if (excluded(name)) {
				r_excluded++;
				continue;
			}
			const String rel = prefix.is_empty() ? name : prefix.path_join(name);
			const String path = p_root.path_join(rel);
			if (!safe_segment(name) || dir->is_link(path)) { return Read::error("containment", "unsafe or linked project entry"); }
			if (dir->current_is_dir()) {
				dirs.push_back(rel);
				continue;
			}
			if (!plain_file(path)) { return Read::error("containment", "expected an accessible, unlinked file"); }
			Ref<FileAccess> file = FileAccess::open(path, FileAccess::READ);
			if (file.is_null()) { return Read::error("io_failed", "source file unreadable"); }
			bytes += file->get_length();
			if (r_files.size() >= 4096 || file->get_length() > 256ULL * 1024 * 1024 || bytes > 2ULL * 1024 * 1024 * 1024) {
				return Read::error("limit", "delivery limit is 4096 files, 256 MiB per file and 2 GiB total");
			}
			const String hash = FileAccess::get_sha256(path);
			if (hash.is_empty()) { return Read::error("io_failed", "could not hash a source file"); }
			r_files[rel] = hash;
		}
	}
	return Dictionary();
}

String digest(const Dictionary &p_files) {
	return JSON::stringify(p_files, "", true).sha256_text();
}

String hash_bytes(const PackedByteArray &p_bytes) {
	unsigned char hash[32];
	if (CryptoCore::sha256(p_bytes.ptr(), p_bytes.size(), hash) != OK) { return String(); }
	return String::hex_encode_buffer(hash, sizeof(hash));
}

bool delivery_name(const String &p_name) {
	return !p_name.is_empty() && p_name.length() <= 80 && !p_name.begins_with(".") && safe_segment(p_name) && !excluded(p_name);
}

// Only raw game frames participate. Audio, prior reports and diff images never
// change the visual identity of a delivery.
Dictionary frame_hashes(const Dictionary &p_files) {
	Dictionary frames;
	for (const String &name : p_files.keys()) {
		if (name.begins_with("frame-") && name.ends_with(".png") && name == name.get_file()) {
			frames[name] = p_files[name];
		}
	}
	return frames;
}

Ref<Image> read_frame(const String &p_path, const String &p_hash, int64_t &r_budget) {
	if (!RAHExportTools::first_link_component(p_path).is_empty() || !plain_file(p_path)) { return Ref<Image>(); }
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null() || file->get_length() < 24 || file->get_length() > 80 * 1024 * 1024) { return Ref<Image>(); }
	// Bound the uncompressed image before allocating pixels. Decode the exact bytes hashed.
	file->set_big_endian(true);
	file->seek(16);
	const uint32_t width = file->get_32();
	const uint32_t height = file->get_32();
	const uint64_t pixels = uint64_t(width) * height;
	if (!pixels || pixels > 16777216 || pixels > uint64_t(r_budget)) { return Ref<Image>(); }
	r_budget -= pixels;
	file->seek(0);
	const PackedByteArray bytes = file->get_buffer(file->get_length());
	if (hash_bytes(bytes) != p_hash) { return Ref<Image>(); }
	Ref<Image> image;
	image.instantiate();
	if (image->load_png_from_buffer(bytes) != OK || image->get_width() != int(width) || image->get_height() != int(height)) { return Ref<Image>(); }
	image->convert(Image::FORMAT_RGBA8);
	return image;
}

bool write_evidence(const String &p_folder, const String &p_name, const PackedByteArray &p_bytes, Dictionary &r_files) {
	const String path = p_folder.path_join(p_name);
	if (p_bytes.is_empty() || FileAccess::exists(path) || !RAHExportTools::first_link_component(path).is_empty()) { return false; }
	Ref<FileAccess> out = FileAccess::open(path, FileAccess::WRITE);
	if (out.is_null() || !out->store_buffer(p_bytes)) { return false; }
	r_files[p_name] = hash_bytes(p_bytes);
	return true;
}

Dictionary compare_screenshots(const Dictionary &p_options, const String &p_root, const String &p_payload, const Dictionary &p_actual, Dictionary &r_files, Dictionary &r_receipt) {
	const String name = p_options["baseline"];
	const String pin = p_options["sha256"];
	int tolerance, allowance;
	if (!delivery_name(name) || pin.length() != 64 || !pin.is_valid_hex_number(false) ||
			!Read::integer(p_options, "tolerance", 0, 0, 255, tolerance) ||
			!Read::integer(p_options, "max_changed_pixels", 0, 0, 16777216, allowance)) {
		return Read::error("bad_argument", "compare requires a baseline delivery name, its screenshots_sha256, tolerance 0..255 and max_changed_pixels 0..16777216");
	}
	const String baseline = p_root.path_join(name);
	Dictionary files;
	int skipped = 0;
	const Dictionary failure = scan(baseline, files, skipped);
	if (!failure.is_empty()) { return failure; }
	const Dictionary expected = frame_hashes(files);
	if (expected.is_empty() || expected.size() > 128 || digest(expected) != pin.to_lower()) {
		return Read::error("conflict", "baseline screenshots differ from the supplied SHA-256");
	}

	Dictionary report;
	report["baseline_sha256"] = pin.to_lower();
	report["screenshots_sha256"] = r_receipt["screenshots_sha256"];
	report["tolerance"] = tolerance;
	report["max_changed_pixels"] = allowance;
	Dictionary names = expected.duplicate();
	names.merge(p_actual);
	Array sorted = names.keys();
	sorted.sort();
	Dictionary frames;
	bool passed = true;
	int64_t budget = 512LL * 1024 * 1024;
	for (const String &frame : sorted) {
		Dictionary row;
		if (!expected.has(frame) || !p_actual.has(frame)) {
			row["status"] = expected.has(frame) ? "missing" : "unexpected";
			row["passed"] = false;
		} else {
			const Ref<Image> before = read_frame(baseline.path_join(frame), expected[frame], budget);
			const Ref<Image> after = read_frame(p_payload.path_join(frame), p_actual[frame], budget);
			if (before.is_null() || after.is_null()) {
				return Read::error("verification_failed", "screenshot changed, unreadable or over comparison limits: " + frame);
			}
			PackedByteArray diff;
			row = RAHExportTools::compare_frame(before, after, tolerance, allowance, diff);
			if (!bool(row["passed"]) && row.has("changed_pixels")) {
				const String filename = "diff-" + frame;
				if (!write_evidence(p_payload, filename, diff, r_files)) { return Read::error("io_failed", "cannot write visual diff"); }
				row["diff"] = filename;
			}
		}
		passed &= bool(row["passed"]);
		frames[frame] = row;
	}
	report["frames"] = frames;
	report["passed"] = passed;
	if (!write_evidence(p_payload, "comparison.json", JSON::stringify(report, "\t", true).to_utf8_buffer(), r_files)) {
		return Read::error("io_failed", "cannot write visual comparison report");
	}
	r_receipt["comparison"] = report;
	return Dictionary();
}

struct Stage {
	String path;
	~Stage() {
		if (path.is_empty() || !RAHExportTools::first_link_component(path).is_empty()) { return; }
		Ref<DirAccess> dir = DirAccess::open(path);
		if (dir.is_valid()) {
			dir->erase_contents_recursive();
			dir.unref();
			DirAccess::remove_absolute(path);
		}
	}
};

bool write_zip(const String &p_src, const String &p_zip, const Dictionary &p_files, const Dictionary &p_additions) {
	Ref<ZIPPacker> zip;
	zip.instantiate();
	if (zip->open(p_zip, ZIPPacker::APPEND_CREATE) != OK) { return false; }
	Array names = p_files.keys();
	names.sort();
	for (const String &name : names) {
		const String path = p_additions.get(name, p_src.path_join(name));
		if (!RAHExportTools::first_link_component(path).is_empty() || !plain_file(path)) { return false; }
		Error err;
		const PackedByteArray data = FileAccess::get_file_as_bytes(path, &err);
		if (err != OK || hash_bytes(data) != String(p_files[name]) || zip->start_file(name) != OK ||
				(!data.is_empty() && zip->write_file(data) != OK) || zip->close_file() != OK) { return false; }
	}
	if (zip->close() != OK) { return false; }
	Ref<ZIPReader> reader;
	reader.instantiate();
	if (reader->open(p_zip) != OK || reader->get_files().size() != names.size()) { return false; }
	for (const String &name : names) {
		if (!reader->file_exists(name, true) || hash_bytes(reader->read_file(name, true)) != String(p_files[name])) { return false; }
	}
	return reader->close() == OK;
}

Dictionary verify_zip(const String &p_zip, const String &p_kind, const String &p_pin, Dictionary &r_receipt) {
	OS *os = OS::get_singleton();
	const String helper = os->get_environment("RAH_VERIFY_ROOT").path_join("tools/rah_verify.py");
	List<String> args;
	for (const String &arg : { String("-I"), helper, p_zip, p_kind, String("--config"), os->get_environment("RAH_VERIFY_CONFIG") }) {
		args.push_back(arg);
	}
	if (!p_pin.is_empty()) {
		args.push_back("--expected-pack-sha256");
		args.push_back(p_pin);
	}
	String output;
	int code = -1;
	if (os->execute(os->get_environment("RAH_VERIFY_PYTHON"), args, &output, &code) != OK || output.length() > 65536) {
		return Read::error("verification_failed", "delivery verifier unavailable");
	}
	const Variant parsed = JSON::parse_string(output);
	if (parsed.get_type() != Variant::DICTIONARY) { return Read::error("verification_failed", "missing verification report"); }
	const Dictionary report = parsed;
	if (String(report.get("sha256", "")) != String(r_receipt["sha256"]) ||
			!RAHExportTools::first_link_component(p_zip).is_empty() || !plain_file(p_zip) ||
			FileAccess::get_sha256(p_zip) != String(r_receipt["sha256"])) {
		return Read::error("verification_failed", "staged ZIP changed during verification");
	}
	if (code != 0 || String(report.get("status", "")) != "passed" ||
			(!p_pin.is_empty() && String(report.get("matched_pack_sha256", "")) != p_pin)) {
		return Read::error("verification_failed", "delivery checks failed, no ZIP published", report);
	}
	r_receipt["verification"] = report;
	return Dictionary();
}

bool publish(const String &p_from, const String &p_to) {
	if (!RAHExportTools::first_link_component(p_from).is_empty() || !RAHExportTools::first_link_component(p_to).is_empty()) { return false; }
#ifdef WINDOWS_ENABLED
	// DirAccess::rename can replace files. MoveFileW fails if the target appeared while staging.
	return MoveFileW((LPCWSTR)p_from.utf16().get_data(), (LPCWSTR)p_to.utf16().get_data()) != 0;
#else
	return false;
#endif
}
} // namespace

Dictionary RAHExportTools::compare_frame(const Ref<Image> &p_before, const Ref<Image> &p_after, int p_tolerance, int p_allowance, PackedByteArray &r_diff) {
	Dictionary row;
	const int w = p_after->get_width();
	const int h = p_after->get_height();
	row["size"] = Array{ w, h };
	r_diff.clear();
	if (p_before->get_size() != p_after->get_size()) {
		row["baseline_size"] = Array{ p_before->get_width(), p_before->get_height() };
		row["passed"] = false;
		row["status"] = "size_mismatch";
		return row;
	}
	const PackedByteArray before = p_before->get_data();
	PackedByteArray after = p_after->get_data();
	const uint8_t *a = before.ptr();
	uint8_t *b = after.ptrw();
	int changed = 0, maximum = 0;
	int left = w, top = h, right = 0, bottom = 0;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++, a += 4, b += 4) {
			int delta = 0;
			for (int c = 0; c < 4; c++) { delta = MAX(delta, Math::abs(int(a[c]) - int(b[c]))); }
			maximum = MAX(maximum, delta);
			if (delta > p_tolerance) {
				changed++;
				left = MIN(left, x);
				top = MIN(top, y);
				right = MAX(right, x);
				bottom = MAX(bottom, y);
				b[0] = b[2] = 255;
				b[1] = 0;
			} else {
				b[0] = b[1] = b[2] = (int(b[0]) + b[1] + b[2]) / 6;
			}
			b[3] = 255;
		}
	}
	row["max_delta"] = maximum;
	row["changed_pixels"] = changed;
	if (changed) { row["bounds"] = Array{ left, top, right - left + 1, bottom - top + 1 }; }
	row["passed"] = changed <= p_allowance;
	row["status"] = changed > p_allowance ? "changed" : maximum ? "tolerated" : "identical";
	if (changed > p_allowance) { r_diff = Image::create_from_data(w, h, false, Image::FORMAT_RGBA8, after)->save_png_to_buffer(); }
	return row;
}

// Pin credits alongside the export. A later workspace edit must never silently
// substitute new text for the notices belonging to this build.
void RAHExportTools::_remember_notices(Artifact &r_artifact) {
	const String root = ProjectSettings::get_singleton()->get_resource_path().path_join("third_party");
	if (!DirAccess::dir_exists_absolute(root)) { return; }
	Dictionary files;
	int skipped = 0;
	if (!scan(root, files, skipped).is_empty()) {
		r_artifact.notices_available = false;
		return;
	}
	for (const String &rel : files.keys()) {
		const String name = rel.get_file().to_upper();
		if (rel.get_slice("/", 0).to_lower() == "redot") { continue; }
		if (name.get_extension() != "" && name.get_extension() != "MD" && name.get_extension() != "TXT") { continue; }
		const String stem = name.get_basename();
		if (stem == "LICENSE" || stem == "LICENCE" || stem == "NOTICE" || stem == "COPYING" || stem == "COPYRIGHT" || stem == "AUTHORS") {
			r_artifact.notices[String("third_party/") + rel] = files[rel];
		}
	}
}

void RAHExportTools::remember_captures(const String &p_run, int64_t p_pid, const Dictionary &p_result) {
	const Array rows = p_result["screenshots"];
	if (rows.is_empty() && !p_result.has("audio")) { return; }
	Artifact artifact;
	const String state = OS::get_singleton()->get_environment("RAH_STATE_DIR").replace("\\", "/");
	artifact.folder = state.path_join("runs").path_join(p_run + "-" + itos(p_pid));
	if (p_result.has("audio")) {
		const Dictionary audio = p_result["audio"];
		const String path = String(audio.get("path", "")).replace("\\", "/");
		if (path != artifact.folder.path_join("audio.wav")) { return; }
		artifact.hashes["audio.wav"] = audio.get("sha256", "");
	}
	for (const Dictionary &row : rows) {
		const String path = String(row.get("path", "")).replace("\\", "/");
		if (path.get_base_dir() != artifact.folder || !path.ends_with(".png")) { return; }
		artifact.hashes[path.get_file()] = row.get("sha256", "");
	}
	artifacts.insert(p_run, artifact);
}

void RAHExportTools::remember_recording(const String &p_staging, const Array &p_recordings) {
	Artifact artifact;
	artifact.recording = JSON::stringify(p_recordings, "\t", true) + "\n";
	artifact.hashes["recordings.json"] = artifact.recording.sha256_text();
	artifacts.insert(p_staging, artifact);
}

Dictionary RAHExportTools::_deliver(const Dictionary &p_args, const String &p_tool) {
	const bool snapshot = p_tool == "project_snapshot";
	const bool zip = p_tool == "project_package";
	const bool verify = zip && bool(p_args.get("verify", false));
	const String pin = p_args.get("expected_pack_sha256", "");
	if (p_args.has("expected_pack_sha256") && (!verify || !p_args.has("snapshot") ||
			pin.length() != 64 || pin[0] == '-' || pin[0] == '+' || !pin.is_valid_hex_number(false) || pin != pin.to_lower())) {
		return Read::error("bad_argument", "expected_pack_sha256 requires a verified source snapshot and a lowercase SHA-256 digest");
	}
	const bool collect = p_tool == "artifact_collect";
	const String workspace = ProjectSettings::get_singleton()->get_resource_path();
	const String state = OS::get_singleton()->get_environment("RAH_STATE_DIR").replace("\\", "/");
	const String snapshots = state.path_join("snapshots");
	const String root = snapshot ? snapshots : OS::get_singleton()->get_environment("RAH_DELIVERY_ROOT").replace("\\", "/");
	for (const String &folder : { state, root }) {
		const Dictionary failure = validate_state_root(folder, workspace);
		if (!failure.is_empty()) { return failure; }
	}
	const String name = p_args.get("name", "");
	if (!snapshot && !delivery_name(name)) {
		return Read::error("bad_argument", "name must be a single visible filename of at most 80 characters");
	}

	String src;
	String id = p_args.get("snapshot", "");
	String recording;
	Dictionary files;
	int skipped = 0;
	if (snapshot) {
		const Dictionary blocked = registry->check_project_switch();
		if (!blocked.is_empty()) { return Read::error("busy", "save changes and collect outstanding jobs before taking a snapshot"); }
		EditorFileSystem *fs = EditorFileSystem::get_singleton();
		if (!fs || fs->is_scanning() || fs->is_importing()) { return Read::error("busy", "wait for imports to finish"); }
		src = workspace;
	} else if (collect || p_args.has("export_id")) {
		if (p_args.has("snapshot")) { return Read::error("bad_argument", "supply exactly one snapshot or export_id"); }
		const String key = p_args[collect ? "artifact_id" : "export_id"];
		const Artifact *artifact = artifacts.getptr(key);
		if (!artifact || (zip && !key.begins_with("export-"))) { return Read::error("not_found", "unknown artifact in this editor. Collect before switching projects"); }
		src = artifact->folder;
		recording = artifact->recording;
		files = artifact->hashes;
	} else {
		if (id.length() != 64 || id[0] == '-' || id[0] == '+' || !id.is_valid_hex_number(false) || id != id.to_lower()) {
			return Read::error("bad_argument", "supply the snapshot hash returned by project_snapshot");
		}
		src = snapshots.path_join(id);
	}
	if (recording.is_empty()) {
		Dictionary actual;
		const Dictionary failure = scan(src, actual, skipped);
		if (!failure.is_empty()) { return failure; }
		if (!snapshot && (skipped || (id.is_empty() ? actual != files : digest(actual) != id))) {
			return Read::error("conflict", "snapshot or artifact changed after creation");
		}
		if (snapshot && !actual.has("project.godot")) { return Read::error("not_found", "missing project.godot"); }
		files = actual;
	}
	if (files.is_empty()) { return Read::error("not_found", "empty delivery"); }
	Dictionary additions;
	if (verify) {
		if (registry->get_denied_capabilities().has("external_process")) {
			return Read::error("denied", "verified packaging requires external_process");
		}
		const String bundle = OS::get_singleton()->get_environment("RAH_VERIFY_ROOT");
		if (OS::get_singleton()->get_environment("RAH_VERIFY_PYTHON").is_empty() || !bundle.is_absolute_path() ||
				!FileAccess::exists(bundle.path_join("tools/rah_verify.py"))) {
			return Read::error("verification_unavailable", "use the portable launcher with --template-python and --template-config");
		}
		if (p_args.has("export_id")) {
			const Artifact &artifact = artifacts.get(p_args["export_id"]);
			if (!artifact.notices_available) { return Read::error("verification_failed", "cannot verify third_party credits"); }
			for (const String &rel : artifact.notices.keys()) {
				if (files.has(rel) && files[rel] == artifact.notices[rel]) { continue; }
				if (files.has(rel) || files.size() >= 4096) { return Read::error("conflict", "cannot include third_party credits"); }
				additions[rel] = workspace.path_join(rel);
				files[rel] = artifact.notices[rel];
			}
		}
		for (const String &notice : { "LICENSE.txt", "COPYRIGHT.txt", "AUTHORS.md", "REDOT_AUTHORS.md" }) {
			const String rel = String("third_party/Redot/") + notice;
			if (files.has(rel)) { continue; }
			const String path = bundle.path_join("licenses").path_join(notice);
			if (files.size() >= 4096 || !first_link_component(path).is_empty() || !plain_file(path)) {
				return Read::error("verification_failed", "cannot include bundled Redot notices");
			}
			additions[rel] = path;
			files[rel] = FileAccess::get_sha256(path);
		}
	}
	if (snapshot) { id = digest(files); }
	const String dest = root.path_join(snapshot ? id : name + (zip ? ".zip" : ""));
	Dictionary receipt;
	Dictionary frames;
	if (collect && String(p_args["artifact_id"]).begins_with("run-")) {
		frames = frame_hashes(files);
		if (!frames.is_empty()) { receipt["screenshots_sha256"] = digest(frames); }
	}
	if (p_args.has("compare")) {
		if (frames.is_empty()) { return Read::error("bad_argument", "compare requires a game run with screenshots"); }
		files = files.duplicate(); // Evidence belongs to the delivery, not to the original artifact.
	}
	receipt["files"] = files;
	if (snapshot) {
		receipt["snapshot"] = id;
		receipt["excluded"] = skipped;
		if (DirAccess::dir_exists_absolute(dest)) {
			Dictionary previous;
			int ignored = 0;
			if (scan(dest, previous, ignored).is_empty() && !ignored && previous == files) { return receipt; }
			return Read::error("conflict", "stored snapshot failed verification");
		}
	} else {
		receipt["path"] = dest;
	}
	if (FileAccess::exists(dest) || DirAccess::dir_exists_absolute(dest) || !first_link_component(dest).is_empty()) {
		return Read::error("conflict", "destination already exists or is linked");
	}
	uint8_t entropy[12];
	if (OS::get_singleton()->get_entropy(entropy, sizeof(entropy)) != OK ||
			DirAccess::make_dir_recursive_absolute(root) != OK || !first_link_component(root).is_empty()) {
		return Read::error("io_failed", "cannot create the delivery root");
	}
	const String temp = root.path_join(".rah-stage-" + String::hex_encode_buffer(entropy, sizeof(entropy)));
	if (DirAccess::make_dir_absolute(temp) != OK) { return Read::error("io_failed", "cannot stage delivery"); }
	Stage stage;
	stage.path = temp;
	const String payload = temp.path_join(zip ? "payload.zip" : "payload");
	if (zip) {
		if (!write_zip(src, payload, files, additions)) { return Read::error("verification_failed", "cannot write or verify ZIP entries"); }
		const String archive_hash = FileAccess::get_sha256(payload);
		if (archive_hash.is_empty()) { return Read::error("verification_failed", "could not hash ZIP"); }
		receipt["sha256"] = archive_hash;
		if (verify) {
			receipt["added_notices"] = additions.keys();
			const Dictionary failure = verify_zip(payload, id.is_empty() ? "windows" : "source", pin, receipt);
			if (!failure.is_empty()) { return failure; }
		}
	} else {
		for (const String &rel : files.keys()) {
			const String path = payload.path_join(rel);
			if (!first_link_component(path).is_empty() || DirAccess::make_dir_recursive_absolute(path.get_base_dir()) != OK) {
				return Read::error("io_failed", "cannot create a staged directory");
			}
			if (!recording.is_empty()) {
				Ref<FileAccess> out = FileAccess::open(path, FileAccess::WRITE);
				if (out.is_null() || !out->store_buffer(recording.to_utf8_buffer())) { return Read::error("io_failed", "cannot save recording"); }
			} else {
				const String source = src.path_join(rel);
				if (!first_link_component(source).is_empty() || !plain_file(source) || DirAccess::copy_absolute(source, path) != OK) {
					return Read::error("io_failed", "cannot copy delivery file");
				}
			}
		}
		if (p_args.has("compare")) {
			const Dictionary failure = compare_screenshots(p_args["compare"], root, payload, frames, files, receipt);
			if (!failure.is_empty()) { return failure; }
		}
		Dictionary copied;
		int ignored = 0;
		if (!scan(payload, copied, ignored).is_empty() || ignored || copied != files) {
			return Read::error("verification_failed", "staged files differ from source");
		}
	}
	if (snapshot) {
		Dictionary current;
		int ignored = 0;
		if (!scan(src, current, ignored).is_empty() || current != files) { return Read::error("conflict", "project changed during snapshot"); }
	}
	if (!publish(payload, dest)) { return Read::error("conflict", "cannot publish to a new destination"); }
	return receipt;
}

void RAHExportTools::_register_delivery_tools() {
#ifdef WINDOWS_ENABLED
	if (OS::get_singleton()->get_environment("RAH_DELIVERY_ROOT").is_empty()) { return; }
	for (const String &name : { "project_snapshot", "project_materialize", "project_package", "artifact_collect" }) {
		Dictionary props;
		Array required;
		Dictionary field;
		field["type"] = "string";
		String description;
		if (name != "project_snapshot") {
			props["name"] = field;
			required.push_back("name");
		}
		if (name == "project_snapshot") {
			description = "Capture saved project files in session storage. Returns snapshot ID, relative filenames with SHA-256 hashes and exclusion count. Save edits first.";
		} else if (name == "artifact_collect") {
			description = "Copy verified artifacts to a new named folder under the delivery root. Use the run_id for screenshots and audio, export_id for builds, or staging ID for adapter recordings from this editor. Screenshot receipts include screenshots_sha256. Optional compare {baseline: prior folder name, sha256: its screenshots_sha256, tolerance?: 0..255 per RGBA channel, max_changed_pixels?: per frame} defaults to exact matching. Inspect comparison.passed and frames. Visual differences publish comparison.json and pixel diffs in the new folder.";
			Dictionary compare, options, integer;
			integer["type"] = "integer";
			options["baseline"] = field;
			options["sha256"] = field;
			options["tolerance"] = integer;
			options["max_changed_pixels"] = integer;
			compare["type"] = "object";
			compare["properties"] = options;
			compare["required"] = Array{ "baseline", "sha256" };
			compare["additionalProperties"] = false;
			props["compare"] = compare;
			props["artifact_id"] = field;
			required.push_back("artifact_id");
		} else {
			props["snapshot"] = field;
			if (name == "project_package") {
				props["export_id"] = field;
				Dictionary verify;
				verify["type"] = "boolean";
				verify["default"] = false;
				verify["description"] = "Include missing Redot notices and export-time third_party credits and check the ZIP before publishing. Source verification runs trusted project code in a fresh session and re-exports Windows Desktop. Requires external_process and portable template setup.";
				props["verify"] = verify;
				Dictionary pin = field.duplicate();
				pin["description"] = "For a snapshot with verify=true, require the cold rebuild to match verification.pack_sha256 from the checked Windows ZIP.";
				props["expected_pack_sha256"] = pin;
				description = "Write and verify a new name.zip under the delivery root. Supply exactly one snapshot hash or current project_export export_id.";
			} else {
				required.push_back("snapshot");
				description = "Copy a verified snapshot into a new editable project folder under the delivery root. Supply a single folder name. Never overwrites.";
			}
		}
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = props;
		schema["required"] = required;
		schema["additionalProperties"] = false;
		Dictionary hints;
		hints["readOnlyHint"] = false;
		hints["destructiveHint"] = false;
		hints["idempotentHint"] = name == "project_snapshot";
		hints["openWorldHint"] = false;
		Dictionary descriptor;
		descriptor["name"] = name;
		descriptor["description"] = description;
		descriptor["input_schema"] = schema;
		descriptor["annotations"] = hints;
		descriptor["contexts"] = Array{ "data", "gpu" };
		if (name != "project_snapshot") { descriptor["requires"] = Array{ "external_side_effects" }; }
		registry->register_core_tool(descriptor, callable_mp(this, &RAHExportTools::_deliver).bind(name));
	}
#endif
}
