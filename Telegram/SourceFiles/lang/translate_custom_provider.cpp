/*
Custom Multi-Engine Free Auto Translate Provider for Telegram Desktop.
*/
#include "lang/translate_custom_provider.h"

#include "base/weak_ptr.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "lang/translate_mtproto_provider.h"
#include "ui/text/text_entity.h"

#include <crl/crl_time.h>
#include <rpl/event_stream.h>

#include <QtCore/QCoreApplication>
#include <QtCore/QHash>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonParseError>
#include <QtCore/QPointer>
#include <QtCore/QUrl>
#include <QtCore/QUuid>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <deque>
#include <memory>
#include <vector>

namespace Ui {
namespace {

constexpr auto kPrefEngineKey = std::string_view("custom_translate_engine");
constexpr auto kPrefAutoStartKey = std::string_view("custom_translate_auto_start");
constexpr auto kPrefOutgoingEnabledKey = std::string_view("custom_translate_outgoing_enabled");
constexpr auto kPrefOutgoingLangKey = std::string_view("custom_translate_outgoing_lang_idx");

constexpr auto kMaxCacheEntries = 4096;
constexpr auto kRequestTimeoutMs = 12000;
constexpr auto kGoogleMaxConcurrent = 4;
constexpr auto kGoogleCooldownMs = crl::time(60 * 1000);
constexpr auto kMicrosoftTokenTtlMs = crl::time(8 * 60 * 1000);

const auto kBrowserUserAgent = QByteArrayLiteral(
	"Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
	"AppleWebKit/537.36 (KHTML, like Gecko) "
	"Chrome/131.0.0.0 Safari/537.36");

const auto kYandexUserAgent = QByteArrayLiteral(
	"ru.yandex.translate/21.15.4.21402814 (Xiaomi Redmi K20 Pro; Android 11)");

rpl::event_stream<CustomTranslateEngine> &EngineChanges() {
	static auto stream = rpl::event_stream<CustomTranslateEngine>();
	return stream;
}

rpl::event_stream<bool> &AutoStartChanges() {
	static auto stream = rpl::event_stream<bool>();
	return stream;
}

rpl::event_stream<bool> &OutgoingEnabledChanges() {
	static auto stream = rpl::event_stream<bool>();
	return stream;
}

rpl::event_stream<int> &OutgoingLangIndexChanges() {
	static auto stream = rpl::event_stream<int>();
	return stream;
}

class TranslationCache final {
public:
	static TranslationCache &Instance() {
		static auto instance = TranslationCache();
		return instance;
	}

	[[nodiscard]] std::optional<QString> get(
			CustomTranslateEngine engine,
			const QString &targetCode,
			const QString &sourceText) const {
		const auto key = makeKey(engine, targetCode, sourceText);
		const auto it = _map.constFind(key);
		if (it != _map.constEnd()) {
			return it.value();
		}
		return std::nullopt;
	}

	void put(
			CustomTranslateEngine engine,
			const QString &targetCode,
			const QString &sourceText,
			const QString &translated) {
		if (translated.isEmpty()) {
			return;
		}
		const auto key = makeKey(engine, targetCode, sourceText);
		if (!_map.contains(key)) {
			if (int(_order.size()) >= kMaxCacheEntries) {
				const auto oldest = _order.front();
				_order.pop_front();
				_map.remove(oldest);
			}
			_order.push_back(key);
		}
		_map.insert(key, translated);
	}

private:
	[[nodiscard]] static QString makeKey(
			CustomTranslateEngine engine,
			const QString &targetCode,
			const QString &sourceText) {
		auto key = QString();
		key.reserve(sourceText.size() + targetCode.size() + 6);
		key.append(QString::number(int(engine)));
		key.append(QChar(':'));
		key.append(targetCode);
		key.append(QChar(':'));
		key.append(sourceText);
		return key;
	}

	QHash<QString, QString> _map;
	std::deque<QString> _order;
};

struct MicrosoftAuthState {
	QByteArray token;
	crl::time fetchedAt = 0;
	bool inFlight = false;
	std::vector<Fn<void(QByteArray)>> waiters;
};

MicrosoftAuthState &MsAuth() {
	static auto state = MicrosoftAuthState();
	return state;
}

QNetworkAccessManager &SharedAuthNetwork() {
	static auto *manager = new QNetworkAccessManager(
		QCoreApplication::instance());
	return *manager;
}

crl::time &GoogleCooldownUntil() {
	static auto until = crl::time(0);
	return until;
}

[[nodiscard]] QString NormalizeGoogleLang(const QString &code) {
	const auto lower = code.toLower();
	if (lower == u"zh"_q) {
		return u"zh-CN"_q;
	}
	return lower;
}

[[nodiscard]] QString NormalizeMicrosoftLang(const QString &code) {
	const auto lower = code.toLower();
	if (lower == u"zh"_q) {
		return u"zh-Hans"_q;
	}
	return lower;
}

[[nodiscard]] QString NormalizeYandexLang(const QString &code) {
	return code.toLower();
}

[[nodiscard]] TextWithEntities MakeTranslatedText(const QString &text) {
	auto result = TextWithEntities{ text };
	TextUtilities::ParseEntities(
		result,
		TextParseLinks | TextParseMentions | TextParseHashtags);
	return result;
}

[[nodiscard]] std::optional<QString> ParseGoogleResponse(
		const QByteArray &body) {
	auto error = QJsonParseError();
	const auto doc = QJsonDocument::fromJson(body, &error);
	if (error.error != QJsonParseError::NoError || !doc.isArray()) {
		return std::nullopt;
	}
	const auto root = doc.array();
	if (root.isEmpty() || !root[0].isArray()) {
		return std::nullopt;
	}
	const auto segments = root[0].toArray();
	auto result = QString();
	for (const auto &segVal : segments) {
		if (!segVal.isArray()) {
			continue;
		}
		const auto seg = segVal.toArray();
		if (!seg.isEmpty() && seg[0].isString()) {
			result += seg[0].toString();
		}
	}
	if (result.isEmpty()) {
		return std::nullopt;
	}
	return result;
}

[[nodiscard]] std::optional<std::vector<QString>> ParseMicrosoftBatchResponse(
		const QByteArray &body,
		int expectedCount) {
	auto error = QJsonParseError();
	const auto doc = QJsonDocument::fromJson(body, &error);
	if (error.error != QJsonParseError::NoError || !doc.isArray()) {
		return std::nullopt;
	}
	const auto root = doc.array();
	if (root.size() != expectedCount) {
		return std::nullopt;
	}
	auto results = std::vector<QString>();
	results.reserve(expectedCount);
	for (const auto &itemVal : root) {
		if (!itemVal.isObject()) {
			return std::nullopt;
		}
		const auto translations = itemVal.toObject().value(u"translations"_q).toArray();
		if (translations.isEmpty() || !translations[0].isObject()) {
			return std::nullopt;
		}
		results.push_back(translations[0].toObject().value(u"text"_q).toString());
	}
	return results;
}

[[nodiscard]] std::optional<std::vector<QString>> ParseYandexBatchResponse(
		const QByteArray &body,
		int expectedCount) {
	auto error = QJsonParseError();
	const auto doc = QJsonDocument::fromJson(body, &error);
	if (error.error != QJsonParseError::NoError || !doc.isObject()) {
		return std::nullopt;
	}
	const auto obj = doc.object();
	if (obj.value(u"code"_q).toInt() != 200) {
		return std::nullopt;
	}
	const auto arr = obj.value(u"text"_q).toArray();
	if (arr.size() != expectedCount) {
		return std::nullopt;
	}
	auto results = std::vector<QString>();
	results.reserve(expectedCount);
	for (const auto &val : arr) {
		results.push_back(val.toString());
	}
	return results;
}

[[nodiscard]] QNetworkRequest MakeBaseRequest(const QUrl &url) {
	auto req = QNetworkRequest(url);
	req.setTransferTimeout(kRequestTimeoutMs);
	req.setHeader(QNetworkRequest::UserAgentHeader, kBrowserUserAgent);
	return req;
}

class MultiEngineTranslateProvider final
	: public TranslateProvider
	, public base::has_weak_ptr {
public:
	explicit MultiEngineTranslateProvider(not_null<Main::Session*> session)
	: _session(session) {
	}

	[[nodiscard]] bool supportsMessageId() const override {
		return false;
	}

	void request(
			TranslateProviderRequest req,
			LanguageId to,
			Fn<void(TranslateProviderResult)> done) override {
		auto list = std::vector<TranslateProviderRequest>();
		list.push_back(std::move(req));
		requestBatch(
			std::move(list),
			to,
			[done = std::move(done)](int, TranslateProviderResult result) {
				done(std::move(result));
			},
			[] {});
	}

	void requestBatch(
			std::vector<TranslateProviderRequest> requests,
			const LanguageId &to,
			Fn<void(int, TranslateProviderResult)> doneOne,
			Fn<void()> doneAll) override {
		if (requests.empty()) {
			doneAll();
			return;
		}
		const auto engine = GetCustomTranslateEngine();
		if (engine == CustomTranslateEngine::Telegram) {
			if (!_mtproto) {
				_mtproto = CreateMTProtoTranslateProvider(_session);
			}
			_mtproto->requestBatch(
				std::move(requests),
				to,
				std::move(doneOne),
				std::move(doneAll));
			return;
		}

		const auto targetCode = to.twoLetterCode();
		if (targetCode.isEmpty()) {
			for (auto i = 0; i != int(requests.size()); ++i) {
				doneOne(i, TranslateProviderResult{
					.error = TranslateProviderError::Unknown,
				});
			}
			doneAll();
			return;
		}

		struct BatchItem {
			int originalIndex = 0;
			QString text;
		};
		auto pending = std::vector<BatchItem>();
		pending.reserve(requests.size());

		auto &cache = TranslationCache::Instance();
		for (auto i = 0; i != int(requests.size()); ++i) {
			const auto &text = requests[i].text.text;
			if (text.trimmed().isEmpty()) {
				doneOne(i, TranslateProviderResult{
					.text = requests[i].text,
				});
				continue;
			}
			if (const auto cached = cache.get(engine, targetCode, text)) {
				doneOne(i, TranslateProviderResult{
					.text = MakeTranslatedText(*cached),
				});
				continue;
			}
			pending.push_back(BatchItem{
				.originalIndex = i,
				.text = text,
			});
		}

		if (pending.empty()) {
			doneAll();
			return;
		}

		struct BatchContext {
			CustomTranslateEngine primaryEngine = CustomTranslateEngine::Auto;
			QString targetCode;
			std::vector<BatchItem> items;
			Fn<void(int, TranslateProviderResult)> doneOne;
			Fn<void()> doneAll;
		};

		auto ctx = std::make_shared<BatchContext>(BatchContext{
			.primaryEngine = engine,
			.targetCode = targetCode,
			.items = std::move(pending),
			.doneOne = std::move(doneOne),
			.doneAll = std::move(doneAll),
		});

		const auto deliverList = [ctx](
				const std::vector<int> &subIndices,
				const std::vector<std::optional<QString>> &translated) {
			auto &c = TranslationCache::Instance();
			for (auto j = 0; j != int(subIndices.size()); ++j) {
				const auto &item = ctx->items[subIndices[j]];
				if (j < int(translated.size()) && translated[j].has_value()) {
					c.put(
						ctx->primaryEngine,
						ctx->targetCode,
						item.text,
						*translated[j]);
					ctx->doneOne(item.originalIndex, TranslateProviderResult{
						.text = MakeTranslatedText(*translated[j]),
					});
				} else {
					ctx->doneOne(item.originalIndex, TranslateProviderResult{
						.error = TranslateProviderError::Unknown,
					});
				}
			}
			ctx->doneAll();
		};

		auto allSubIndices = std::vector<int>(ctx->items.size());
		for (auto i = 0; i != int(ctx->items.size()); ++i) {
			allSubIndices[i] = i;
		}

		const auto collectTexts = [ctx](const std::vector<int> &subIndices) {
			auto texts = std::vector<QString>();
			texts.reserve(subIndices.size());
			for (const auto idx : subIndices) {
				texts.push_back(ctx->items[idx].text);
			}
			return texts;
		};

		if (engine == CustomTranslateEngine::Microsoft) {
			runMicrosoftBatch(
				collectTexts(allSubIndices),
				targetCode,
				[deliverList, allSubIndices](
						std::vector<std::optional<QString>> res) {
					deliverList(allSubIndices, res);
				});
			return;
		}

		if (engine == CustomTranslateEngine::Yandex) {
			runYandexBatch(
				collectTexts(allSubIndices),
				targetCode,
				[deliverList, allSubIndices](
						std::vector<std::optional<QString>> res) {
					deliverList(allSubIndices, res);
				});
			return;
		}

		if (engine == CustomTranslateEngine::Google) {
			runGoogleBatch(
				collectTexts(allSubIndices),
				targetCode,
				[deliverList, allSubIndices](
						std::vector<std::optional<QString>> res) {
					deliverList(allSubIndices, res);
				});
			return;
		}

		// Auto mode: Google (unless on 429 cooldown) -> Microsoft -> Yandex.
		const auto weak = base::make_weak(this);
		const auto fallbackToYandex = [=, this](std::vector<int> failedIndices) {
			if (!weak) {
				return;
			}
			if (failedIndices.empty()) {
				ctx->doneAll();
				return;
			}
			runYandexBatch(
				collectTexts(failedIndices),
				targetCode,
				[deliverList, failedIndices](
						std::vector<std::optional<QString>> res) {
					deliverList(failedIndices, res);
				});
		};

		const auto fallbackToMicrosoft = [=, this](std::vector<int> failedIndices) {
			if (!weak) {
				return;
			}
			if (failedIndices.empty()) {
				ctx->doneAll();
				return;
			}
			runMicrosoftBatch(
				collectTexts(failedIndices),
				targetCode,
				[=](std::vector<std::optional<QString>> res) {
					if (!weak) {
						return;
					}
					auto &c = TranslationCache::Instance();
					auto stillFailed = std::vector<int>();
					for (auto j = 0; j != int(failedIndices.size()); ++j) {
						const auto &item = ctx->items[failedIndices[j]];
						if (j < int(res.size()) && res[j].has_value()) {
							c.put(
								ctx->primaryEngine,
								ctx->targetCode,
								item.text,
								*res[j]);
							ctx->doneOne(
								item.originalIndex,
								TranslateProviderResult{
									.text = MakeTranslatedText(*res[j]),
								});
						} else {
							stillFailed.push_back(failedIndices[j]);
						}
					}
					fallbackToYandex(std::move(stillFailed));
				});
		};

		if (crl::now() < GoogleCooldownUntil()) {
			fallbackToMicrosoft(std::move(allSubIndices));
			return;
		}

		runGoogleBatch(
			collectTexts(allSubIndices),
			targetCode,
			[=](std::vector<std::optional<QString>> res) {
				if (!weak) {
					return;
				}
				auto &c = TranslationCache::Instance();
				auto failed = std::vector<int>();
				for (auto j = 0; j != int(allSubIndices.size()); ++j) {
					const auto &item = ctx->items[allSubIndices[j]];
					if (j < int(res.size()) && res[j].has_value()) {
						c.put(
							ctx->primaryEngine,
							ctx->targetCode,
							item.text,
							*res[j]);
						ctx->doneOne(
							item.originalIndex,
							TranslateProviderResult{
								.text = MakeTranslatedText(*res[j]),
							});
					} else {
						failed.push_back(allSubIndices[j]);
					}
				}
				fallbackToMicrosoft(std::move(failed));
			});
	}

private:
	void runGoogleBatch(
			std::vector<QString> texts,
			const QString &targetCode,
			Fn<void(std::vector<std::optional<QString>>)> done) {
		struct GoogleState {
			std::vector<QString> texts;
			QString targetLang;
			std::vector<std::optional<QString>> results;
			Fn<void(std::vector<std::optional<QString>>)> done;
			int nextIndex = 0;
			int active = 0;
			bool finished = false;
		};
		auto state = std::make_shared<GoogleState>(GoogleState{
			.texts = std::move(texts),
			.targetLang = NormalizeGoogleLang(targetCode),
			.results = {},
			.done = std::move(done),
		});
		state->results.resize(state->texts.size());

		if (state->texts.empty()) {
			state->done(std::move(state->results));
			return;
		}

		const auto weak = base::make_weak(this);
		auto pump = std::make_shared<Fn<void()>>();
		*pump = [=, this]() {
			if (!weak || state->finished) {
				return;
			}
			while (state->active < kGoogleMaxConcurrent
				&& state->nextIndex < int(state->texts.size())) {
				const auto idx = state->nextIndex++;
				++state->active;

				const auto url = QUrl(
					u"https://translate.googleapis.com/translate_a/single"
					"?client=gtx&sl=auto&tl=%1&dt=t"_q.arg(state->targetLang));
				auto req = MakeBaseRequest(url);
				req.setHeader(
					QNetworkRequest::ContentTypeHeader,
					QByteArrayLiteral("application/x-www-form-urlencoded; charset=UTF-8"));
				const auto body = QByteArrayLiteral("q=")
					+ QUrl::toPercentEncoding(state->texts[idx]);

				const auto reply = _network.post(req, body);
				const auto replyPtr = QPointer<QNetworkReply>(reply);
				QObject::connect(reply, &QNetworkReply::finished, [=] {
					if (replyPtr) {
						const auto status = replyPtr->attribute(
							QNetworkRequest::HttpStatusCodeAttribute).toInt();
						if (status == 429) {
							GoogleCooldownUntil() = crl::now() + kGoogleCooldownMs;
						}
						if (replyPtr->error() == QNetworkReply::NoError) {
							state->results[idx] = ParseGoogleResponse(
								replyPtr->readAll());
						}
						replyPtr->deleteLater();
					}
					if (!weak || state->finished) {
						return;
					}
					--state->active;
					if (state->nextIndex >= int(state->texts.size())
						&& state->active == 0) {
						state->finished = true;
						auto callback = std::move(state->done);
						auto results = std::move(state->results);
						*pump = nullptr;
						callback(std::move(results));
					} else {
						(*pump)();
					}
				});
			}
		};
		(*pump)();
	}

	void fetchMicrosoftToken(bool forceRefresh, Fn<void(QByteArray)> done) {
		auto &auth = MsAuth();
		const auto now = crl::now();
		if (!forceRefresh
			&& !auth.token.isEmpty()
			&& (now - auth.fetchedAt) < kMicrosoftTokenTtlMs) {
			done(auth.token);
			return;
		}
		if (forceRefresh) {
			auth.token.clear();
			auth.fetchedAt = 0;
		}
		auth.waiters.push_back(std::move(done));
		if (auth.inFlight) {
			return;
		}
		auth.inFlight = true;
		const auto req = MakeBaseRequest(
			QUrl(u"https://edge.microsoft.com/translate/auth"_q));
		const auto reply = SharedAuthNetwork().get(req);
		const auto replyPtr = QPointer<QNetworkReply>(reply);
		QObject::connect(reply, &QNetworkReply::finished, [=] {
			auto token = QByteArray();
			if (replyPtr) {
				if (replyPtr->error() == QNetworkReply::NoError) {
					token = replyPtr->readAll().trimmed();
				}
				replyPtr->deleteLater();
			}
			auto &a = MsAuth();
			a.inFlight = false;
			if (!token.isEmpty()) {
				a.token = token;
				a.fetchedAt = crl::now();
			}
			auto waiters = std::move(a.waiters);
			a.waiters.clear();
			for (auto &waiter : waiters) {
				if (waiter) {
					waiter(token);
				}
			}
		});
	}

	void runMicrosoftBatch(
			std::vector<QString> texts,
			const QString &targetCode,
			Fn<void(std::vector<std::optional<QString>>)> done,
			bool retriedAuth = false) {
		const auto count = int(texts.size());
		if (count == 0) {
			done({});
			return;
		}
		const auto weak = base::make_weak(this);
		const auto textsShared = std::make_shared<std::vector<QString>>(
			std::move(texts));
		const auto doneShared = std::make_shared<
			Fn<void(std::vector<std::optional<QString>>)>>(std::move(done));

		fetchMicrosoftToken(retriedAuth, [=, this](QByteArray token) {
			if (!weak) {
				return;
			}
			if (token.isEmpty()) {
				(*doneShared)(std::vector<std::optional<QString>>(count));
				return;
			}
			auto arr = QJsonArray();
			for (const auto &text : *textsShared) {
				auto obj = QJsonObject();
				obj.insert(u"Text"_q, text);
				arr.append(obj);
			}
			const auto payload = QJsonDocument(arr).toJson(
				QJsonDocument::Compact);
			const auto url = QUrl(
				u"https://api-edge.cognitive.microsofttranslator.com/translate"
				"?api-version=3.0&to=%1"_q.arg(NormalizeMicrosoftLang(targetCode)));
			auto req = MakeBaseRequest(url);
			req.setHeader(
				QNetworkRequest::ContentTypeHeader,
				QByteArrayLiteral("application/json; charset=UTF-8"));
			req.setRawHeader(
				QByteArrayLiteral("Authorization"),
				QByteArrayLiteral("Bearer ") + token);

			const auto reply = _network.post(req, payload);
			const auto replyPtr = QPointer<QNetworkReply>(reply);
			QObject::connect(reply, &QNetworkReply::finished, [=, this] {
				auto status = 0;
				auto body = QByteArray();
				auto err = QNetworkReply::UnknownNetworkError;
				if (replyPtr) {
					status = replyPtr->attribute(
						QNetworkRequest::HttpStatusCodeAttribute).toInt();
					err = replyPtr->error();
					if (err == QNetworkReply::NoError) {
						body = replyPtr->readAll();
					}
					replyPtr->deleteLater();
				}
				if (!weak) {
					return;
				}
				if ((status == 401 || status == 403) && !retriedAuth) {
					runMicrosoftBatch(
						*textsShared,
						targetCode,
						std::move(*doneShared),
						true);
					return;
				}
				auto out = std::vector<std::optional<QString>>(count);
				if (err == QNetworkReply::NoError) {
					if (const auto parsed = ParseMicrosoftBatchResponse(body, count)) {
						for (auto i = 0; i != count; ++i) {
							out[i] = (*parsed)[i];
						}
					}
				}
				(*doneShared)(std::move(out));
			});
		});
	}

	void runYandexBatch(
			std::vector<QString> texts,
			const QString &targetCode,
			Fn<void(std::vector<std::optional<QString>>)> done) {
		const auto count = int(texts.size());
		if (count == 0) {
			done({});
			return;
		}
		const auto ucid = QUuid::createUuid().toString(QUuid::Id128);
		const auto url = QUrl(
			u"https://translate.yandex.net/api/v1/tr.json/translate"
			"?srv=android&lang=%1&ucid=%2"_q.arg(
				NormalizeYandexLang(targetCode),
				ucid));
		auto req = MakeBaseRequest(url);
		req.setHeader(QNetworkRequest::UserAgentHeader, kYandexUserAgent);
		req.setHeader(
			QNetworkRequest::ContentTypeHeader,
			QByteArrayLiteral("application/x-www-form-urlencoded; charset=UTF-8"));

		auto body = QByteArray();
		for (auto i = 0; i != count; ++i) {
			if (i > 0) {
				body.append('&');
			}
			body.append("text=");
			body.append(QUrl::toPercentEncoding(texts[i]));
		}

		const auto weak = base::make_weak(this);
		const auto reply = _network.post(req, body);
		const auto replyPtr = QPointer<QNetworkReply>(reply);
		QObject::connect(reply, &QNetworkReply::finished, [=] {
			auto out = std::vector<std::optional<QString>>(count);
			if (replyPtr) {
				if (replyPtr->error() == QNetworkReply::NoError) {
					if (const auto parsed = ParseYandexBatchResponse(
							replyPtr->readAll(),
							count)) {
						for (auto i = 0; i != count; ++i) {
							out[i] = (*parsed)[i];
						}
					}
				}
				replyPtr->deleteLater();
			}
			if (!weak) {
				return;
			}
			done(std::move(out));
		});
	}

	const not_null<Main::Session*> _session;
	std::unique_ptr<TranslateProvider> _mtproto;
	QNetworkAccessManager _network;
};

} // namespace

CustomTranslateEngine GetCustomTranslateEngine() {
	const auto raw = Core::App().settings().readPref<int>(
		kPrefEngineKey,
		int(CustomTranslateEngine::Auto));
	if (raw >= int(CustomTranslateEngine::Auto)
		&& raw <= int(CustomTranslateEngine::Telegram)) {
		return static_cast<CustomTranslateEngine>(raw);
	}
	return CustomTranslateEngine::Auto;
}

void SetCustomTranslateEngine(CustomTranslateEngine engine) {
	if (GetCustomTranslateEngine() == engine) {
		return;
	}
	Core::App().settings().writePref<int>(kPrefEngineKey, int(engine));
	Core::App().saveSettingsDelayed();
	EngineChanges().fire_copy(engine);
}

rpl::producer<CustomTranslateEngine> CustomTranslateEngineValue() {
	return rpl::single(
		GetCustomTranslateEngine()
	) | rpl::then(EngineChanges().events());
}

QString CustomTranslateEngineName(CustomTranslateEngine engine) {
	switch (engine) {
	case CustomTranslateEngine::Auto:
		return u"Auto (Google + Fallback)"_q;
	case CustomTranslateEngine::Google:
		return u"Google Translate"_q;
	case CustomTranslateEngine::Microsoft:
		return u"Microsoft Translator"_q;
	case CustomTranslateEngine::Yandex:
		return u"Yandex Translate"_q;
	case CustomTranslateEngine::Telegram:
		return u"Telegram (MTProto)"_q;
	}
	return u"Auto (Google + Fallback)"_q;
}

bool GetCustomAutoTranslateImmediate() {
	return Core::App().settings().readPref<bool>(kPrefAutoStartKey, true);
}

void SetCustomAutoTranslateImmediate(bool enabled) {
	if (GetCustomAutoTranslateImmediate() == enabled) {
		return;
	}
	Core::App().settings().writePref<bool>(kPrefAutoStartKey, enabled);
	Core::App().saveSettingsDelayed();
	AutoStartChanges().fire_copy(enabled);
}

rpl::producer<bool> CustomAutoTranslateImmediateValue() {
	return rpl::single(
		GetCustomAutoTranslateImmediate()
	) | rpl::then(AutoStartChanges().events());
}

bool GetCustomAutoTranslateOutgoing() {
	return Core::App().settings().readPref<bool>(kPrefOutgoingEnabledKey, false);
}

void SetCustomAutoTranslateOutgoing(bool enabled) {
	if (GetCustomAutoTranslateOutgoing() == enabled) {
		return;
	}
	Core::App().settings().writePref<bool>(kPrefOutgoingEnabledKey, enabled);
	Core::App().saveSettingsDelayed();
	OutgoingEnabledChanges().fire_copy(enabled);
}

rpl::producer<bool> CustomAutoTranslateOutgoingValue() {
	return rpl::single(
		GetCustomAutoTranslateOutgoing()
	) | rpl::then(OutgoingEnabledChanges().events());
}

const std::vector<OutgoingLangOption> &CustomOutgoingLangOptions() {
	static const auto options = std::vector<OutgoingLangOption>{
		{ u"auto"_q, u"AUTO"_q, u"Auto (Match Chat / English)"_q },
		{ u"en"_q, u"EN"_q, u"English"_q },
		{ u"vi"_q, u"VI"_q, u"Tiếng Việt"_q },
		{ u"zh"_q, u"ZH"_q, u"中文 (Chinese)"_q },
		{ u"ja"_q, u"JA"_q, u"日本語 (Japanese)"_q },
		{ u"ko"_q, u"KO"_q, u"한국어 (Korean)"_q },
		{ u"ru"_q, u"RU"_q, u"Русский (Russian)"_q },
		{ u"fr"_q, u"FR"_q, u"Français (French)"_q },
		{ u"de"_q, u"DE"_q, u"Deutsch (German)"_q },
		{ u"es"_q, u"ES"_q, u"Español (Spanish)"_q },
		{ u"th"_q, u"TH"_q, u"ไทย (Thai)"_q },
		{ u"id"_q, u"ID"_q, u"Bahasa Indonesia"_q },
	};
	return options;
}

int GetCustomOutgoingTargetLangIndex() {
	const auto &opts = CustomOutgoingLangOptions();
	const auto raw = Core::App().settings().readPref<int>(
		kPrefOutgoingLangKey,
		0);
	if (raw >= 0 && raw < int(opts.size())) {
		return raw;
	}
	return 0;
}

void SetCustomOutgoingTargetLangIndex(int index) {
	const auto &opts = CustomOutgoingLangOptions();
	if (index < 0 || index >= int(opts.size())) {
		return;
	}
	if (GetCustomOutgoingTargetLangIndex() == index) {
		return;
	}
	Core::App().settings().writePref<int>(kPrefOutgoingLangKey, index);
	Core::App().saveSettingsDelayed();
	OutgoingLangIndexChanges().fire_copy(index);
}

QString GetCustomOutgoingTargetLangCode() {
	return CustomOutgoingLangOptions()[GetCustomOutgoingTargetLangIndex()].code;
}

QString GetCustomOutgoingTargetLangBadge() {
	return CustomOutgoingLangOptions()[GetCustomOutgoingTargetLangIndex()].shortBadge;
}

QString GetCustomOutgoingTargetLangName() {
	return CustomOutgoingLangOptions()[GetCustomOutgoingTargetLangIndex()].displayName;
}

rpl::producer<int> CustomOutgoingTargetLangIndexValue() {
	return rpl::single(
		GetCustomOutgoingTargetLangIndex()
	) | rpl::then(OutgoingLangIndexChanges().events());
}

void TranslateOutgoingText(
		not_null<Main::Session*> session,
		const QString &text,
		LanguageId to,
		Fn<void(std::optional<QString>)> done) {
	auto provider = std::shared_ptr<TranslateProvider>(
		CreateCustomTranslateProvider(session));
	auto req = TranslateProviderRequest{
		.text = TextWithEntities{ text },
	};
	provider->request(
		std::move(req),
		to,
		[provider, done = std::move(done)](TranslateProviderResult result) {
			if (result.text.has_value()
				&& !result.text->text.trimmed().isEmpty()) {
				done(result.text->text);
			} else {
				done(std::nullopt);
			}
		});
}

std::unique_ptr<TranslateProvider> CreateCustomTranslateProvider(
		not_null<Main::Session*> session) {
	return std::make_unique<MultiEngineTranslateProvider>(session);
}

} // namespace Ui
