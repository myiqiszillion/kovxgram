/*
KovxGram Pro Settings, Anti-Delete Registry, and Native RAM Optimizer.
*/
#include "core/kovx_settings.h"

#include "core/application.h"
#include "core/core_settings.h"

#include <rpl/event_stream.h>
#include <deque>
#include <string_view>

#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#endif // Q_OS_WIN

namespace Kovx {
namespace {

constexpr auto kPrefGhostMode = std::string_view("kovx_ghost_mode");
constexpr auto kPrefAntiDelete = std::string_view("kovx_anti_delete");
constexpr auto kPrefExactSeconds = std::string_view("kovx_exact_seconds");
constexpr auto kPrefAutoTrimRam = std::string_view("kovx_auto_trim_ram");
constexpr auto kMaxDeletedTracked = 50000;

rpl::event_stream<bool> &GhostModeChanges() {
	static auto stream = rpl::event_stream<bool>();
	return stream;
}

rpl::event_stream<bool> &AntiDeleteChanges() {
	static auto stream = rpl::event_stream<bool>();
	return stream;
}

rpl::event_stream<bool> &ExactSecondsChanges() {
	static auto stream = rpl::event_stream<bool>();
	return stream;
}

rpl::event_stream<bool> &AutoTrimRamChanges() {
	static auto stream = rpl::event_stream<bool>();
	return stream;
}

struct DeletedTracker {
	base::flat_set<FullMsgId> ids;
	std::deque<FullMsgId> order;
};

DeletedTracker &DeletedMessages() {
	static auto tracker = DeletedTracker();
	return tracker;
}

#ifdef Q_OS_WIN
[[nodiscard]] double CurrentWorkingSetMb() {
	PROCESS_MEMORY_COUNTERS pmc = {};
	pmc.cb = sizeof(pmc);
	if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
		return double(pmc.WorkingSetSize) / (1024.0 * 1024.0);
	}
	return 0.0;
}
#endif // Q_OS_WIN

} // namespace

bool GhostMode() {
	return Core::App().settings().readPref<bool>(kPrefGhostMode, false);
}

void SetGhostMode(bool enabled) {
	if (GhostMode() == enabled) {
		return;
	}
	Core::App().settings().writePref<bool>(kPrefGhostMode, enabled);
	Core::App().saveSettingsDelayed();
	GhostModeChanges().fire_copy(enabled);
}

rpl::producer<bool> GhostModeValue() {
	return rpl::single(GhostMode()) | rpl::then(GhostModeChanges().events());
}

bool AntiDelete() {
	return Core::App().settings().readPref<bool>(kPrefAntiDelete, true);
}

void SetAntiDelete(bool enabled) {
	if (AntiDelete() == enabled) {
		return;
	}
	Core::App().settings().writePref<bool>(kPrefAntiDelete, enabled);
	Core::App().saveSettingsDelayed();
	AntiDeleteChanges().fire_copy(enabled);
}

rpl::producer<bool> AntiDeleteValue() {
	return rpl::single(AntiDelete()) | rpl::then(AntiDeleteChanges().events());
}

bool ShowExactSeconds() {
	return Core::App().settings().readPref<bool>(kPrefExactSeconds, false);
}

void SetShowExactSeconds(bool enabled) {
	if (ShowExactSeconds() == enabled) {
		return;
	}
	Core::App().settings().writePref<bool>(kPrefExactSeconds, enabled);
	Core::App().saveSettingsDelayed();
	ExactSecondsChanges().fire_copy(enabled);
}

rpl::producer<bool> ShowExactSecondsValue() {
	return rpl::single(ShowExactSeconds())
		| rpl::then(ExactSecondsChanges().events());
}

bool AutoTrimRam() {
	return Core::App().settings().readPref<bool>(kPrefAutoTrimRam, true);
}

void SetAutoTrimRam(bool enabled) {
	if (AutoTrimRam() == enabled) {
		return;
	}
	Core::App().settings().writePref<bool>(kPrefAutoTrimRam, enabled);
	Core::App().saveSettingsDelayed();
	AutoTrimRamChanges().fire_copy(enabled);
}

rpl::producer<bool> AutoTrimRamValue() {
	return rpl::single(AutoTrimRam()) | rpl::then(AutoTrimRamChanges().events());
}

void MarkDeletedMessage(FullMsgId id) {
	if (!id) {
		return;
	}
	auto &tracker = DeletedMessages();
	if (tracker.ids.contains(id)) {
		return;
	}
	if (int(tracker.order.size()) >= kMaxDeletedTracked) {
		tracker.ids.remove(tracker.order.front());
		tracker.order.pop_front();
	}
	tracker.ids.emplace(id);
	tracker.order.push_back(id);
}

bool IsDeletedMessage(FullMsgId id) {
	return id && DeletedMessages().ids.contains(id);
}

RamTrimResult TrimMemoryNow() {
	auto result = RamTrimResult();
#ifdef Q_OS_WIN
	result.beforeMb = CurrentWorkingSetMb();
	SetProcessWorkingSetSize(
		GetCurrentProcess(),
		static_cast<SIZE_T>(-1),
		static_cast<SIZE_T>(-1));
	result.afterMb = CurrentWorkingSetMb();
	result.freedMb = std::max(0.0, result.beforeMb - result.afterMb);
#endif // Q_OS_WIN
	return result;
}

} // namespace Kovx
