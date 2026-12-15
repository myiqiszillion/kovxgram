/*
KovxGram Pro Settings, Anti-Delete Registry, and Native RAM Optimizer.
*/
#pragma once

#include "data/data_msg_id.h"
#include <rpl/producer.h>

namespace Kovx {

struct RamTrimResult {
	double beforeMb = 0.0;
	double afterMb = 0.0;
	double freedMb = 0.0;
};

[[nodiscard]] bool GhostMode();
void SetGhostMode(bool enabled);
[[nodiscard]] rpl::producer<bool> GhostModeValue();

[[nodiscard]] bool AntiDelete();
void SetAntiDelete(bool enabled);
[[nodiscard]] rpl::producer<bool> AntiDeleteValue();

[[nodiscard]] bool ShowExactSeconds();
void SetShowExactSeconds(bool enabled);
[[nodiscard]] rpl::producer<bool> ShowExactSecondsValue();

[[nodiscard]] bool AutoTrimRam();
void SetAutoTrimRam(bool enabled);
[[nodiscard]] rpl::producer<bool> AutoTrimRamValue();

void MarkDeletedMessage(FullMsgId id);
[[nodiscard]] bool IsDeletedMessage(FullMsgId id);

RamTrimResult TrimMemoryNow();

} // namespace Kovx
