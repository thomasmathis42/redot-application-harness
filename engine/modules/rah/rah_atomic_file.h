/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/
#pragma once

// Shared by the launcher and editor module. Destinations of renames must not exist:
// DirAccess's Windows overwrite path removes the destination before moving.
namespace RAHAtomicFile {
enum Slot { TARGET, TEMPORARY, ASIDE };

template <typename Action, typename Wait>
bool retry(Action p_action, Wait p_wait) {
	int elapsed = 0;
	int delay = 10;
	while (!p_action()) {
		if (elapsed >= 2000) { return false; }
		const int pause = delay < 2000 - elapsed ? delay : 2000 - elapsed;
		p_wait(pause);
		elapsed += pause;
		delay = delay < 100 ? delay * 2 : 200;
	}
	return true;
}

template <typename Write, typename Verify, typename Exists, typename Rename, typename Remove, typename Wait>
bool replace(Write p_write, Verify p_verify, Exists p_exists, Rename p_rename, Remove p_remove, Wait p_wait) {
	// Verify by reopening after close: buffered writers can report success on failure.
	if (!p_write() || !p_verify(TEMPORARY)) {
		p_remove(TEMPORARY);
		return false;
	}
	const bool had_target = p_exists(TARGET);
	if (had_target && !retry([&]() { return p_rename(TARGET, ASIDE); }, p_wait)) {
		p_remove(TEMPORARY);
		return false;
	}
	if (!retry([&]() { return p_rename(TEMPORARY, TARGET); }, p_wait)) {
		// Keep both recovery copies if even restoring the aside is blocked.
		if (!had_target || retry([&]() { return p_rename(ASIDE, TARGET); }, p_wait)) {
			p_remove(TEMPORARY);
		}
		return false;
	}
	if (!p_verify(TARGET)) {
		// The installed bytes are ours; retain the aside until verification succeeds.
		if (p_remove(TARGET) && had_target) {
			retry([&]() { return p_rename(ASIDE, TARGET); }, p_wait);
		}
		return false;
	}
	return !had_target || p_remove(ASIDE);
}
}
