/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/

#pragma once

#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "core/variant/dictionary.h"

class Image;
class RAHRegistry;
class EditorExportPreset;

// One supervised child process for release-parity runs. On Windows it starts suspended,
// joins a kill-on-close job before its first instruction, hides its window and gets an
// isolated user-data environment. Other platforms track only the direct child.
struct RAHChildProcess {
	int64_t pid = 0;
	void *process = nullptr;
	void *job = nullptr;
	bool contained = false;

	// Test seam: forces a failure in the containment steps (1: job creation, 2: job
	// configuration, 3: assignment of the process). Set only by unit tests.
	static int test_containment_failure;

	// p_environment maps names to values; an empty value removes the name. Inherited
	// variables whose upper-cased name begins with one of p_scrub_prefixes are dropped first.
	// On Windows the process is started suspended and never resumed unless it joined the
	// job: when containment is unavailable the process is terminated and
	// ERR_CANT_ACQUIRE_RESOURCE returned.
	Error start(const String &p_executable, const Vector<String> &p_arguments, const String &p_working_directory, const Dictionary &p_environment, const Vector<String> &p_scrub_prefixes = Vector<String>());
	// One argument as CommandLineToArgvW reads it back unchanged.
	static String quote_argument(const String &p_argument);
	bool running() const;
	// -1 while the process runs or when it never started.
	int64_t exit_code() const;
	bool tree_running() const;
	void terminate();
	void close();
};

// Release-parity runs (design, section 11): in-process export through the editor's export
// platform, and a run of the official template on the exported pack.
class RAHExportTools : public Object {
	GDCLASS(RAHExportTools, Object);
	friend struct RAHExportToolsTestAccess;
	static RAHExportTools *singleton;
	RAHRegistry *registry = nullptr;
	uint64_t next_export = 1;
	uint64_t next_run = 1;

	struct TemplatePlayer {
		bool finished = false;
		bool killed = false;
		bool stopped = false;
		RAHChildProcess child;
		Dictionary result;
		String log_path;
		String probe_prefix;
		uint64_t start_msec = 0;
		uint64_t cleanup_deadline_msec = 0;
		double timeout = 0;
		// Starts the template process; refuses with containment_unavailable when it cannot be contained.
		Dictionary _start_child(const String &p_executable, const Vector<String> &p_arguments, const String &p_working_directory, const Dictionary &p_environment, const Dictionary &p_info);
		void _warning(const String &p_code, const String &p_message);
		void _finish_template();
		bool poll(uint64_t p_now);
	} players[4];
	int player_count = 1;
	bool active = false;
	Dictionary group;
	String network_host;
	int check_count = 0;

	// Only successful producers in this editor can issue artifact IDs.
	struct Artifact {
		String folder;
		Dictionary hashes;
		Dictionary notices;
		bool notices_available = true;
		String recording;
	};
	void _remember_notices(Artifact &r_artifact);
	HashMap<String, Artifact> artifacts;
	void _register_delivery_tools();
	Dictionary _deliver(const Dictionary &p_args, const String &p_tool);
	Dictionary _project_export(const Dictionary &p_args);
	Dictionary _game_run_template(const Dictionary &p_args);
	Dictionary _poll_template();
	Dictionary _test_block(const Dictionary &p_args);
	// Exports one preset into a new run folder. Returns an error, or an empty dictionary
	// with the result in r_info; r_primary receives the main output file. With
	// p_official_only a preset that names a custom template is refused.
	Dictionary _export(const String &p_preset, const Variant &p_path, bool p_debug, bool p_official_only, Dictionary &r_info, String &r_primary);

protected:
	static void _bind_methods() {}

public:
	static RAHExportTools *get_singleton() { return singleton; }
	// Both inputs must be decoded RGBA8 game frames.
	static Dictionary compare_frame(const Ref<Image> &p_before, const Ref<Image> &p_after, int p_tolerance, int p_allowance, PackedByteArray &r_diff);
	void remember_captures(const String &p_run, int64_t p_pid, const Dictionary &p_result);
	void remember_recording(const String &p_staging, const Array &p_recordings);
	bool is_active() const { return active; }
	// game_stop on a pending template run: terminates it unless it already exited on its own.
	bool stop_run();
	void register_tools(RAHRegistry *p_registry);

	// Pure helpers, unit tested.
	// A path inside the export folder: relative, no escapes. Codes: path_escape.
	static Dictionary relative_output(const String &p_path, String &r_path);
	// The sanitised default file name stem for a preset.
	static String default_stem(const String &p_preset_name);
	// Splits an engine log into capped lines and parsed diagnostics. The version banner and
	// the blank line after it are dropped. At most p_max_lines lines are kept.
	static void parse_log(const String &p_text, Array &r_lines, Array &r_errors, Array &r_warnings, bool &r_truncated, int p_max_lines = 2000, bool p_banner = true);
	// Reads a log file with a byte budget: all of a small file, otherwise a head and a tail
	// (the middle is skipped and r_truncated set). Never loads the whole file. r_size is the
	// file size and r_read the bytes actually read.
	static void read_log(const String &p_path, Array &r_lines, Array &r_errors, Array &r_warnings, bool &r_truncated, int64_t &r_size, int64_t &r_read);
	// duration: clean exit 0 (the --quit-after limit or a quit with code 0); exited: any other
	// code from the game; crash: abnormal status; timeout is decided by the caller.
	static String classify_exit(int64_t p_exit_code);
	// True when text from the export system talks about signing or keystore data.
	static bool signing_text(const String &p_text);
	// The first signing option the preset needs but has no data for, or empty: Windows
	// codesigning with an explicit identity (automatic selection needs none) and a signed
	// Android release without a keystore.
	static String signing_gap(const Ref<EditorExportPreset> &p_preset, bool p_debug);
	// The decision itself, from option values (codesign/enable, codesign/identity_type, codesign/identity,
	// package/signed, keystore/release) that already include environment overrides.
	static String signing_gap_of(const Dictionary &p_options, bool p_debug);
	// The first component of an absolute path (from the volume root down) that is a link,
	// junction or other reparse point, or empty.
	static String first_link_component(const String &p_path);
	// True when p_path is p_parent or below it (case-insensitive on Windows).
	static bool is_inside(const String &p_path, const String &p_parent);
	// Checks the sandbox state folder: absolute, canonical, outside the workspace and free of
	// links from the volume root down. Codes: not_ready, containment.
	static Dictionary validate_state_root(const String &p_state, const String &p_workspace);
	// The first entry below p_root (relative path) that is a link, or empty. r_complete is
	// false when the entry budget ran out.
	static String first_link_below(const String &p_root, bool &r_complete);
	// Why a GDExtension dependency target would write outside the export folder ("absolute",
	// "escapes", "invalid"), or empty when it stays inside.
	static String dependency_target_problem(const String &p_target);
	// Every enabled GDExtension configuration under res:// is checked for the preset's
	// feature tags. Returns an unsafe_dependency_target error or an empty dictionary.
	static Dictionary check_extension_dependencies(const Ref<EditorExportPreset> &p_preset, bool p_debug);
	// The custom template option the preset sets (custom_template/debug or /release), or empty.
	static String custom_template_option(const Ref<EditorExportPreset> &p_preset, bool p_debug, bool p_any);
	// Arguments for the template executable. p_pack may be empty for an embedded pack.
	static Vector<String> template_arguments(const String &p_pack, int p_fps, int p_quit_after, const String &p_log, const PackedStringArray &p_user_args);
	// Environment overrides that isolate user data under p_root and drop RAH sandbox variables.
	static Dictionary isolated_environment(const String &p_root);
	static Dictionary validate_user_args(const Variant &p_value, PackedStringArray &r_args);

	RAHExportTools();
	~RAHExportTools();
};
