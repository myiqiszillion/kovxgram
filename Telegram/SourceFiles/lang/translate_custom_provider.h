/*
Custom Multi-Engine Free Auto Translate Provider for Telegram Desktop.
Supports Auto (Google + Microsoft + Yandex fallback), Google, Microsoft (Batch),
Yandex (Batch), and Telegram (MTProto), with shared LRU caching.
*/
#pragma once

#include <translate_provider.h>

#include <rpl/producer.h>
#include <QtCore/QString>
#include <memory>
#include <optional>
#include <vector>

namespace Main {
class Session;
} // namespace Main

namespace Ui {

enum class CustomTranslateEngine : int {
	Auto = 0,
	Google = 1,
	Microsoft = 2,
	Yandex = 3,
	Telegram = 4,
};

struct OutgoingLangOption {
	QString code;
	QString shortBadge;
	QString displayName;
};

[[nodiscard]] CustomTranslateEngine GetCustomTranslateEngine();
void SetCustomTranslateEngine(CustomTranslateEngine engine);
[[nodiscard]] rpl::producer<CustomTranslateEngine> CustomTranslateEngineValue();
[[nodiscard]] QString CustomTranslateEngineName(CustomTranslateEngine engine);

[[nodiscard]] bool GetCustomAutoTranslateImmediate();
void SetCustomAutoTranslateImmediate(bool enabled);
[[nodiscard]] rpl::producer<bool> CustomAutoTranslateImmediateValue();

[[nodiscard]] bool GetCustomAutoTranslateOutgoing();
void SetCustomAutoTranslateOutgoing(bool enabled);
[[nodiscard]] rpl::producer<bool> CustomAutoTranslateOutgoingValue();

[[nodiscard]] const std::vector<OutgoingLangOption> &CustomOutgoingLangOptions();
[[nodiscard]] int GetCustomOutgoingTargetLangIndex();
void SetCustomOutgoingTargetLangIndex(int index);
[[nodiscard]] QString GetCustomOutgoingTargetLangCode();
[[nodiscard]] QString GetCustomOutgoingTargetLangBadge();
[[nodiscard]] QString GetCustomOutgoingTargetLangName();
[[nodiscard]] rpl::producer<int> CustomOutgoingTargetLangIndexValue();

void TranslateOutgoingText(
	not_null<Main::Session*> session,
	const QString &text,
	LanguageId to,
	Fn<void(std::optional<QString>)> done);

[[nodiscard]] std::unique_ptr<TranslateProvider> CreateCustomTranslateProvider(
	not_null<Main::Session*> session);

} // namespace Ui
