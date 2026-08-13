#include "Features/RemoteControl/DevBenchBridge.h"

// Registers our tools into the devbench test bench over its C-ABI. Gated by
// DEVBENCH_BRIDGE_ENABLED (set by CMake when the devbench-api port is available);
// otherwise this file compiles to an empty Install(). Inert at runtime when no
// devbench plugin is present (GetDevBenchInterface001() returns null).
//
// The communityshaders.* tools below expose Twisted Shaders' graphics-feature, inspect,
// capture, shadercache, and settings operations through the single devbench
// host over both MCP and REST. Each is namespaced to avoid collisions in devbench's
// shared registry; the action / kind / inputSchema shapes are stable so clients can
// rely on them.

#ifdef DEVBENCH_BRIDGE_ENABLED

#	include "Feature.h"
#	include "FeatureIssues.h"
#	include "Features/LightLimitFix/ShadowCasterManager.h"
#	include "Features/RenderDoc.h"
#	include "Features/ScreenshotFeature.h"
#	include "Globals.h"
#	include "Profiler.h"
#	include "ShaderCache.h"
#	include "State.h"

#	include <DevBenchAPI.h>
#	include <nlohmann/json.hpp>

#	include <algorithm>
#	include <chrono>
#	include <cstring>
#	include <functional>
#	include <future>
#	include <memory>
#	include <optional>
#	include <stdexcept>

namespace
{
	using json = nlohmann::json;

	// Current render frame, used as a coarse "enqueued at" stamp so callers can poll
	// inspect(kind=state) until frame_count advances past it (i.e. a queued main-thread
	/**
	 * @brief Retrieves the current render frame count.
	 *
	 * Safe to call from any thread.
	 *
	 * @return uint The current frame count, or 0 if global state is unavailable.
	 */
	uint EnqueuedFrame()
	{
		return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
	}

	// Shared C-ABI handler body. The whole request — parse, dispatch, dump — is wrapped
	// so NO exception ever crosses the DLL boundary, and a_write is called exactly once.
	// `a_build` is a plain function pointer (no captures) so this composes with the
	/**
	 * @brief Wraps a DevBench tool handler to safely marshal exceptions into JSON error responses.
	 *
	 * Parses JSON arguments from the input string, invokes the builder function, and writes
	 * the resulting JSON response to the sink via the provided callback. All exceptions are
	 * caught and converted to standardized JSON error objects to prevent C++ exceptions from
	 * crossing the DLL boundary.
	 *
	 * @param a_build Function that builds a JSON response from parsed request arguments.
	 * @param a_argsJson JSON-formatted request arguments as a string; null or empty string
	 *                   defaults to an empty JSON object.
	 * @param a_sink Opaque destination handle passed to the write callback.
	 * @param a_write Callback function invoked exactly once to write the serialized JSON response.
	 */
	void RunHandler(json (*a_build)(const json&), const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		json out;
		try {
			json args = json::object();
			if (a_argsJson && *a_argsJson)
				args = json::parse(a_argsJson);  // throws on malformed input
			if (!args.is_object())
				throw std::runtime_error("arguments must be a JSON object");
			out = a_build(args);
		} catch (const std::exception& e) {
			out = json{ { "error", "invalid request" }, { "detail", e.what() } };
		} catch (...) {
			out = json{ { "error", "unknown handler error" } };
		}
		const std::string dumped = out.dump();
		a_write(a_sink, dumped.c_str());
	}

	// Run a task on the main thread and return its result. Bridge handlers run on devbench's
	// listener thread; work that touches state the render/UI thread mutates (A/B fields, JSON
	// snapshots, feature settings, capture triggers) must marshal or it races. Blocks the
	// handler briefly, bounded so a stalled main thread (e.g. mid-load) can't hang it.
	//
	// The body may have SIDE EFFECTS (set/reset apply settings; capture triggers a frame), so a
	// `cancelled` flag is checked at task entry: if we already gave up waiting, the task skips
	// the body rather than mutating state after we reported a timeout. shared_ptr state so a
	// task that runs after we return doesn't dangle. (Best-effort: a task that starts exactly at
	/**
	 * @brief Executes a callable on the main thread and waits for its result.
	 *
	 * Schedules the callable to run on the main thread via SKSE's task interface with a 5-second
	 * timeout. If the timeout elapses, sets an internal flag to prevent delayed side effects.
	 *
	 * @param a_run Callable that returns a JSON result.
	 * @return The JSON result from `a_run()`, or an error JSON object if the task interface is
	 * unavailable, execution times out, or an exception is thrown.
	 */
	json RunOnMainThread(std::function<json()> a_run)
	{
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		auto prom = std::make_shared<std::promise<json>>();
		auto cancelled = std::make_shared<std::atomic<bool>>(false);
		auto fut = prom->get_future();
		task->AddTask([prom, cancelled, run = std::move(a_run)]() {
			if (cancelled->load(std::memory_order_acquire))
				return;  // handler already timed out and returned — don't run a side-effecting body late
			try {
				prom->set_value(run());
			} catch (const std::exception& e) {
				prom->set_value(json{ { "error", "task threw on main thread" }, { "detail", e.what() } });
			} catch (...) {
				prom->set_value(json{ { "error", "task threw on main thread" }, { "detail", "non-std exception" } });
			}
		});
		if (fut.wait_for(std::chrono::milliseconds(5000)) != std::future_status::ready) {
			cancelled->store(true, std::memory_order_release);
			return json{ { "error", "main thread did not run within 5000ms (mid-load?)" } };
		}
		return fut.get();
	}

	// ---- feature: list / get / set / reset / toggle -----------------------------------

	json MismatchesToJson(const std::vector<Util::CacheInvalidation::CacheMismatch>& a_mismatches)
	{
		json out = json::array();
		for (const auto& mismatch : a_mismatches) {
			out.push_back(json{
				{ "kind", magic_enum::enum_name(mismatch.kind) },
				{ "shortName", mismatch.shortName },
				{ "feature", mismatch.feature },
				{ "detail", mismatch.detail },
				{ "nowPresent", mismatch.nowPresent },
			});
		}
		return out;
	}

	// Build one feature entry, including restart-gated metadata so `list` answers
	/**
	 * @brief Constructs a JSON object describing a feature's state and any pending restart-required changes.
	 *
	 * Includes feature metadata (name, version, category, load state, etc.) and, if the feature 
	 * has restart-required fields, an array of those fields with their pending status determined 
	 * by comparing boot values against current live settings.
	 *
	 * @return json Feature entry with metadata and optional restart fields array.
	 */
	json FeatureEntry(Feature* f)
	{
		json entry{
			{ "name", f->GetName() },
			{ "shortName", f->GetShortName() },
			{ "loaded", f->loaded },
			{ "version", f->version },
			{ "category", std::string(f->GetCategory()) },
			{ "isCore", f->IsCore() },
			{ "inMenu", f->IsInMenu() },
		};

		const auto fields = f->GetRestartRequiredFields();
		if (!fields.empty()) {
			json restartFields = json::array();
			const auto* liveBase = reinterpret_cast<const unsigned char*>(f->GetSettingsBlob());
			const size_t liveSize = f->GetSettingsBlobSize();
			for (const auto& field : fields) {
				bool pending = false;
				// Compare against remaining bytes (not offset+size, which can overflow and turn
				// a bad metadata entry into an out-of-bounds memcmp).
				if (liveBase && field.jsonKey && field.size != 0 &&
					field.offset <= liveSize && field.size <= liveSize - field.offset) {
					const void* boot = f->GetBootValue(field.jsonKey);
					if (boot && std::memcmp(boot, liveBase + field.offset, field.size) != 0)
						pending = true;
				}
				restartFields.push_back(json{
					{ "key", field.jsonKey ? field.jsonKey : "" },
					{ "label", field.label ? field.label : "" },
					{ "pending", pending },
				});
			}
			entry["restartFields"] = restartFields;
		}
		return entry;
	}

	// Collects keys of a_incoming that a_known has no counterpart for, as dotted
	// paths, recursing into nested groups. The settings serializers drop keys they
	// don't recognize, so a mis-nested or misspelled key would otherwise apply
	// nothing while still reporting success.
	void CollectUnknownSettingKeys(const json& a_incoming, const json& a_known,
		const std::string& a_prefix, std::vector<std::string>& a_out)
	{
		if (!a_incoming.is_object())
			return;
		for (auto it = a_incoming.begin(); it != a_incoming.end(); ++it) {
			const std::string path = a_prefix.empty() ? it.key() : a_prefix + "." + it.key();
			if (!a_known.is_object() || !a_known.contains(it.key()))
				a_out.push_back(path);
			else if (it.value().is_object())
				CollectUnknownSettingKeys(it.value(), a_known[it.key()], path, a_out);
		}
	}

	/**
	 * @brief Dispatches feature management operations (list, get, set, reset, toggle).
	 * 
	 * Validates parameters and executes the requested feature operation, returning
	 * success or error details in JSON format.
	 * 
	 * @param a_args JSON object specifying the action and operation parameters.
	 * @return JSON object containing the operation result or error information.
	 */
	json BuildFeatureResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string("list"));

		if (action == "list") {
			// Marshal: FeatureEntry reads Feature::loaded and restart-gated settings bytes that
			// main-thread toggles / settings-loads mutate.
			return RunOnMainThread([]() {
				json out = json::array();
				for (auto* f : Feature::GetFeatureList())
					out.push_back(FeatureEntry(f));
				return out;
			});
		}

		const std::string shortName = a_args.value("shortName", std::string{});

		if (action == "toggle") {
			// Match over the full feature list (NOT FindFeatureByShortName, which only
			// matches *loaded* features — that makes toggle one-way: you could disable a
			// feature but never re-enable it).
			Feature* target = nullptr;
			if (!shortName.empty()) {
				for (auto* f : Feature::GetFeatureList()) {
					if (f->GetShortName() == shortName) {
						target = f;
						break;
					}
				}
			}
			if (!target)
				return json{ { "error", "unknown or missing shortName" }, { "shortName", shortName } };
			auto* task = SKSE::GetTaskInterface();
			if (!task)
				return json{ { "error", "SKSE task interface unavailable" }, { "shortName", shortName } };
			const uint frame = EnqueuedFrame();
			// If `enabled` is omitted we flip the CURRENT value — but that read must happen on
			// the main thread INSIDE the task: computing !target->loaded here on the listener
			// thread lets concurrent toggles all observe the same stale value and enqueue
			// identical results. With an explicit `enabled`, apply it verbatim.
			// Threading contract: Feature::loaded is a public flag the render pipeline reads
			// per-frame via ForEachLoadedFeature without synchronization, hot-toggled by direct
			// assignment — touch it ONLY on the main thread. The applied value is reported via
			// the communityshaders.feature.changed event (authoritative; the response can't know an
			// implicit flip's result synchronously).
			const bool hasExplicit = a_args.contains("enabled");
			const bool explicitVal = a_args.value("enabled", false);
			task->AddTask([target, hasExplicit, explicitVal, shortName]() {
				const bool applied = hasExplicit ? explicitVal : !target->loaded;
				target->loaded = applied;
				if (auto* dvb = DevBenchAPI::GetDevBenchInterface001()) {
					const std::string payload = json{ { "shortName", shortName }, { "enabled", applied } }.dump();
					dvb->EmitEvent("communityshaders.feature.changed", payload.c_str());
				}
			});
			json r{ { "action", "toggle" }, { "shortName", shortName }, { "queued", true }, { "enqueued_at_frame", frame } };
			if (hasExplicit)
				r["requested"] = explicitVal;  // implicit flip's result arrives via the event
			return r;
		}

		if (shortName.empty())
			return json{ { "error", "missing required parameter 'shortName'" }, { "action", action } };

		// get / set / reset operate on a loaded feature. FindFeatureByShortName filters on
		// Feature::loaded, which queued toggle tasks mutate on the main thread — so resolve the
		// target INSIDE the main-thread path for each action, never on the listener thread.

		if (action == "get") {
			return RunOnMainThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				json blob;
				feature->SaveSettings(blob);
				return blob;
			});
		}

		// Live runtime stats (not persisted settings) via Feature::GetDiagnostics;
		// see LightLimitFix for the reference override. Empty object if unimplemented.
		if (action == "diagnostics") {
			return RunOnMainThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				return feature->GetDiagnostics();
			});
		}

		// Live runtime-only debug flags (never persisted to SettingsUser.json)
		// via Feature::GetRuntimeFlags/SetRuntimeFlag; see LightLimitFix for
		// the reference override. Empty object / false if unimplemented.
		if (action == "runtimeGet") {
			return RunOnMainThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				return feature->GetRuntimeFlags();
			});
		}

		if (action == "runtimeSet") {
			if (!a_args.contains("name") || !a_args["name"].is_string())
				return json{ { "error", "missing required string parameter 'name'" } };
			if (!a_args.contains("value") || !a_args["value"].is_boolean())
				return json{ { "error", "missing required boolean parameter 'value'" } };
			std::string flagName = a_args["name"];
			bool flagValue = a_args["value"];
			return RunOnMainThread([shortName, flagName, flagValue]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				if (!feature->SetRuntimeFlag(flagName, flagValue))
					return json{
						{ "error", "unrecognized runtime flag" },
						{ "shortName", shortName },
						{ "name", flagName },
						{ "hint", "must match a key from feature(action='runtimeGet')" }
					};
				logger::info("DevBenchBridge: feature(runtimeSet, {}, {}) applied", shortName, flagName);
				return json{ { "action", "runtimeSet" }, { "shortName", shortName }, { "name", flagName }, { "applied", true } };
			});
		}

		// set / reset resolve + apply on the main thread and report the real outcome: an invalid
		// shortName must NOT come back as a fake success. Synchronous (LoadSettings is fast), so
		// the lookup race is avoided AND the caller learns whether the mutation actually applied.
		if (action == "set") {
			if (!a_args.contains("settings") || !a_args["settings"].is_object())
				return json{ { "error", "missing required object parameter 'settings'" } };
			json blob = a_args["settings"];
			return RunOnMainThread([blob, shortName]() mutable -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				try {
					// WITH_DEFAULT deserialization fills a blob's absent keys
					// from a fresh default, not the live value; merge first.
					json current;
					feature->SaveSettings(current);
					// The saved blob is the canonical shape, so reject anything it
					// doesn't name rather than deserializing it away to a silent
					// no-op the caller sees as applied. Skipped when the feature
					// has no override to compare against.
					if (current.is_object()) {
						std::vector<std::string> unknown;
						CollectUnknownSettingKeys(blob, current, "", unknown);
						if (!unknown.empty())
							return json{
								{ "error", "unrecognized setting key(s); nothing applied" },
								{ "shortName", shortName },
								{ "unknownKeys", unknown },
								{ "hint", "keys must match the shape from feature(action='get'); nested groups such as ShadowSettings must be nested, not flattened" }
							};
					}
					current.merge_patch(blob);
					feature->LoadSettings(current);
					logger::info("DevBenchBridge: feature(set, {}) applied", shortName);
					return json{ { "action", "set" }, { "shortName", shortName }, { "applied", true } };
				} catch (const std::exception& e) {
					return json{ { "error", "LoadSettings threw" }, { "shortName", shortName }, { "detail", e.what() } };
				}
			});
		}

		if (action == "reset") {
			return RunOnMainThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				try {
					feature->RestoreDefaultSettings();
					logger::info("DevBenchBridge: feature(reset, {}) applied", shortName);
					return json{ { "action", "reset" }, { "shortName", shortName }, { "applied", true } };
				} catch (const std::exception& e) {
					return json{ { "error", "RestoreDefaultSettings threw" }, { "shortName", shortName }, { "detail", e.what() } };
				}
			});
		}

		return json{ { "error", "unknown action (list|get|set|reset|toggle|diagnostics|runtimeGet|runtimeSet)" }, { "action", action } };
	}

	/**
	 * @brief Handles feature-related DevBench tool requests.
	 *
	 * Routes feature operations (list, get, set, reset, toggle) through the standard
	 * handler wrapper to ensure exceptions do not cross the DLL boundary and exactly
	 * one response is written to the output sink.
	 */
	void FeatureToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler(&BuildFeatureResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds inspection data for the specified kind query (state, profiler, or shader cache).
	 *
	 * @param a_args JSON object containing the inspection query; must include a required `kind` field.
	 *               Optional `filter` parameter narrows profiler results to entries whose name contains the filter string.
	 * @return JSON object with the requested inspection data, or an error object if `kind` is missing or unsupported.
	 *         For `kind="state"`, includes plugin name and frame count.
	 *         For `kind="profiler"`, includes GPU/CPU timing statistics and per-pass history samples.
	 *         For `kind="shadercache"`, includes compilation status and task/failure counts.
	 */

	json BuildInspectResult(const json& a_args)
	{
		const std::string kind = a_args.value("kind", std::string{});
		if (kind.empty())
			return json{ { "error", "missing required parameter 'kind'" } };

		if (kind == "state") {
			return json{
				{ "plugin", "CommunityShaders" },
				{ "frame_count", EnqueuedFrame() },
			};
		}
		if (kind == "profiler") {
			const std::string filter = a_args.value("filter", std::string{});
			return RunOnMainThread([filter]() -> json {
				auto* profiler = globals::profiler;
				if (!profiler)
					return json{ { "error", "profiler unavailable" } };
				json passes = json::array();
				for (const auto& r : profiler->GetResults()) {
					if (!r.valid)
						continue;
					if (!filter.empty() && r.name.find(filter) == std::string::npos)
						continue;
					json entry{
						{ "name", r.name },
						{ "gpuMs", r.gpuTimeMs },
						{ "gpuAvgMs", r.avgMs },
						{ "gpuP95Ms", r.p95Ms },
						{ "gpuP99Ms", r.p99Ms },
						{ "cpuMs", r.cpuTimeMs },
						{ "cpuAvgMs", r.cpuAvgMs },
					};
					json hist = json::array();
					for (uint32_t i = 0; i < r.historyCount; ++i)
						hist.push_back(r.GetHistorySample(i));
					entry["gpuHistory"] = hist;
					passes.push_back(entry);
				}
				return json{
					{ "totalGpuMs", profiler->GetTotalTimeMs() },
					{ "totalCpuMs", profiler->GetCpuTotalTimeMs() },
					{ "frame_count", EnqueuedFrame() },
					{ "passes", passes },
				};
			});
		}
		return out;
	}

	json RecentFailuresToJson(const std::vector<SIE::ShaderCache::CompileFailure>& a_failures)
	{
		json out = json::array();
		for (const auto& f : a_failures) {
			out.push_back(json{
				{ "key", f.key },
				{ "path", f.path },
				{ "error", f.error },
				{ "epoch", f.epoch },
				{ "frame", f.frame },
			});
		}
		return out;
	}

	json BuildInspectShadercacheResult(const json&)
	{
		// Built from thread-safe ShaderCache accessors. Poll completedTasks against a
		// pre-deploy snapshot to know a hot-reloaded shader finished; a rising
		// failedTasks / currentFailedCount surfaces an otherwise-invisible failed compile;
		// recentFailures identifies WHICH shader (source file + feature defines) and why.
		auto* cache = globals::shaderCache;
		if (!cache)
			return json{ { "error", "shader cache unavailable" } };
		return json{
			{ "compiling", cache->IsCompiling() },
			{ "completedTasks", cache->GetCompletedTasks() },
			{ "totalTasks", cache->GetTotalTasks() },
			{ "failedTasks", cache->GetFailedTasks() },
			{ "currentFailedCount", cache->GetCurrentFailedCount() },
			{ "recentFailures", RecentFailuresToJson(cache->GetRecentCompileFailures()) },
			{ "diskHitTasks", cache->GetDiskHitTasks() },
			{ "digestDecidedTasks", cache->GetDigestDecidedTasks() },
			{ "digestComputeCount", cache->GetDigestComputeCount() },
			{ "digestComputeTimeUs", cache->GetDigestComputeTimeUs() },
			{ "frame_count", EnqueuedFrame() },
			// Rollback/backup-slot state, mirrored by the restorePrevious/acceptRebuild actions.
			{ "diskCacheHeld", cache->IsDiskCacheHeld() },
			{ "featureSetChanged", cache->HasFeatureSetChanges() },
			{ "featureSetRevertPending", cache->HasFeatureSetRevertPending() },
			{ "featureSetCacheBackedUp", cache->HasFeatureSetCacheBackup() },
			{ "previousDiskCacheAvailable", cache->HasPreviousDiskCache() },
			{ "cacheMismatches", MismatchesToJson(cache->GetCacheMismatches()) },
			{ "previousCacheMismatches", MismatchesToJson(cache->GetPreviousCacheMismatches()) },
		};
	}

	json FeatureIssueToJson(const FeatureIssues::FeatureIssueInfo& a_issue)
	{
		return json{
			{ "shortName", a_issue.shortName },
			{ "displayName", a_issue.displayName },
			{ "version", a_issue.version },
			{ "issueType", magic_enum::enum_name(a_issue.issueType) },
			{ "rejectionReason", a_issue.rejectionReason },
			{ "replacementFeature", a_issue.replacementFeature },
			{ "replacementFeatureDisplayName", a_issue.replacementFeatureDisplayName },
			{ "replacementFeatureInstalled", a_issue.replacementFeatureInstalled },
			{ "replacementFeatureModLink", a_issue.replacementFeatureModLink },
			{ "userMessage", a_issue.userMessage },
			{ "minimumVersionRequired", a_issue.minimumVersionRequired },
			{ "modifiedShaderDirectory", a_issue.modifiedShaderDirectory },
			{ "iniPath", a_issue.iniPath },
			{ "removedInVersion", a_issue.removedInVersion.string(".") },
		};
	}

	// FeatureIssues' backing vector is main-thread-owned (populated at boot and by the
	// in-menu refresh action) with no lock of its own -- marshal onto the main thread
	// like every other main-thread-state read in this file, rather than racing it.
	json BuildInspectFeatureIssuesResult(const json&)
	{
		return RunOnMainThread([]() -> json {
			json issues = json::array();
			for (const auto& issue : FeatureIssues::GetFeatureIssues())
				issues.push_back(FeatureIssueToJson(issue));
			return json{
				{ "featureIssues", issues },
				{ "hasIssues", FeatureIssues::HasFeatureIssues() },
				{ "hasObsoleteShaderModifyingFeatures", FeatureIssues::HasObsoleteShaderModifyingFeatures() },
				{ "hasPotentialShaderModifyingFeatures", FeatureIssues::HasPotentialShaderModifyingFeatures() },
			};
		});
	}

	void InspectFeatureIssuesHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler(&BuildInspectFeatureIssuesResult, a_argsJson, a_sink, a_write);
	}

	// Light Limit Fix shadow-scheduler diagnostics. RequestSchedSnapshot is thread-safe
	// (snapshot copied under a mutex by the render thread) and primes the scheduler to
	// keep filling it for a short window, so a first idle call may return valid=false --
	// poll again after a frame. Light pointers are hex strings (JSON-number-safe).
	json BuildInspectShadowsResult(const json&)
	{
		const auto snap = ShadowCasterManager::RequestSchedSnapshot();
		json lights = json::array();
		for (const auto& [ptr, reason] : snap.demoted)
			lights.push_back(json{
				{ "ptr", std::format("{:#018x}", ptr) },
				{ "reason", ShadowCasterManager::SchedReasonName(reason) },
			});
		json slots = json::array();
		// Bucketed from tile.size, not renderedScale, which reflects the requested
		// scale -- a starved light can request full and get only the smallest tile.
		int classes[5] = {};
		int classNone = 0;  // tileSize == 0: no atlas tile, distinct from the smallest class
		const float baseTexels = snap.baseTileTexels > 0.0f ? snap.baseTileTexels : 2048.0f;
		for (const auto& s : snap.slots) {
			if (s.tileSize == 0) {
				classNone++;
			} else {
				int cls = 0;
				const float tileScale = static_cast<float>(s.tileSize) / baseTexels;
				for (float step = 1.0f; tileScale < step && cls < 4; step *= 0.5f)
					cls++;
				classes[cls]++;
			}
			slots.push_back(json{
				{ "slot", s.index },
				{ "ptr", std::format("{:#018x}", s.light) },
				{ "importance", s.importance },
				{ "score", s.score },
				{ "desiredScale", s.desiredScale },
				{ "budgetScale", s.budgetScale },
				{ "pendingScale", s.pendingScale },
				{ "renderedScale", s.renderedScale },
				{ "tile", json{ { "x", s.tileX }, { "y", s.tileY }, { "size", s.tileSize }, { "contentValid", s.tileContentValid } } },
				{ "geomListSize", s.geomListSize },
				{ "staticValid", s.staticValid },
				{ "staticEmpty", s.staticEmpty },
				{ "upload", json{ { "recorded", s.uploadRecorded }, { "paramY", s.uploadParamY }, { "range", s.uploadRange } } },
				{ "suppressed", s.suppressed },
				{ "promoted", s.promoted },
				{ "redrawnThisFrame", s.redrawnThisFrame },
				{ "schedDirty", s.schedDirty },
				{ "dirtyStallFrames", s.dirtyStallFrames },
				{ "redrawScore", s.redrawScore },
				{ "lastDrawnFrame", s.lastDrawnFrame },
				{ "cameraHold", s.cameraHold },
			});
		}
		if (kind == "shadows") {
			// Light Limit Fix shadow-scheduler / atlas / demand diagnostics (OS #393 form).
			// RequestSchedSnapshot is thread-safe and primes the scheduler; a first idle
			// call may return valid=false -- poll again after a frame.
			const auto snap = ShadowCasterManager::RequestSchedSnapshot();
			json lights = json::array();
			for (const auto& [ptr, reason] : snap.demoted)
				lights.push_back(json{
					{ "ptr", std::format("{:#018x}", ptr) },
					{ "reason", ShadowCasterManager::SchedReasonName(reason) },
				});
			json slots = json::array();
			// Bucketed from tile.size, not renderedScale, which reflects the requested
			// scale -- a starved light can request full and get only the smallest tile.
			int classes[5] = {};
			int classNone = 0;  // tileSize == 0: no atlas tile, distinct from the smallest class
			const float baseTexels = snap.baseTileTexels > 0.0f ? snap.baseTileTexels : 2048.0f;
			for (const auto& s : snap.slots) {
				if (s.tileSize == 0) {
					classNone++;
				} else {
					int cls = 0;
					const float tileScale = static_cast<float>(s.tileSize) / baseTexels;
					for (float step = 1.0f; tileScale < step && cls < 4; step *= 0.5f)
						cls++;
					classes[cls]++;
				}
				slots.push_back(json{
					{ "slot", s.index },
					{ "ptr", std::format("{:#018x}", s.light) },
					{ "importance", s.importance },
					{ "score", s.score },
					{ "desiredScale", s.desiredScale },
					{ "budgetScale", s.budgetScale },
					{ "pendingScale", s.pendingScale },
					{ "renderedScale", s.renderedScale },
					{ "tile", json{ { "x", s.tileX }, { "y", s.tileY }, { "size", s.tileSize }, { "contentValid", s.tileContentValid } } },
					{ "geomListSize", s.geomListSize },
					{ "staticValid", s.staticValid },
					{ "staticEmpty", s.staticEmpty },
					{ "upload", json{ { "recorded", s.uploadRecorded }, { "paramY", s.uploadParamY }, { "range", s.uploadRange } } },
					{ "suppressed", s.suppressed },
					{ "promoted", s.promoted },
					{ "redrawnThisFrame", s.redrawnThisFrame },
					{ "schedDirty", s.schedDirty },
					{ "dirtyStallFrames", s.dirtyStallFrames },
					{ "redrawScore", s.redrawScore },
					{ "lastDrawnFrame", s.lastDrawnFrame },
					{ "cameraHold", s.cameraHold },
				});
			}
			return json{
				{ "valid", snap.valid },
				{ "frame", snap.frame },
				{ "total", snap.total },
				{ "chosen", snap.chosen },
				{ "excess", snap.excess },
				{ "invalidCamera", snap.invalidCamera },
				{ "invalidPortal", snap.invalidPortal },
				{ "invalidFrustum", snap.invalidFrustum },
				{ "invalidLod", snap.invalidLod },
				{ "invalidOther", snap.invalidOther },
				{ "slotsInUse", snap.slotsInUse },
				{ "lights", lights },
				{ "slots", slots },
				{ "classes", json{ { "full", classes[0] }, { "half", classes[1] }, { "quarter", classes[2] }, { "eighth", classes[3] }, { "sixteenth", classes[4] }, { "none", classNone } } },
				{ "atlas", json{
							   { "dim", snap.atlasDim },
							   { "baseTileTexels", snap.baseTileTexels },
							   { "capacityCells", snap.atlasCapacityCells },
							   { "occupancy", snap.atlasOccupancy },
							   { "vramBytes", snap.atlasVramBytes },
							   { "tileReallocs", snap.atlasTileReallocs },
							   { "ownerInvalidations", snap.atlasOwnerInvalidations },
							   { "allocDenied", snap.atlasAllocDenied },
							   { "cpuAccumUsAvg", snap.cpuAccumUsAvg },
							   { "cpuSubmitUsAvg", snap.cpuSubmitUsAvg },
							   { "cpuEnableUsAvg", snap.cpuEnableUsAvg },
						   } },
				{ "budget", json{
								{ "avgLightCostUs", snap.avgLightCostUs },
								{ "avgRedrawsPerFrame", snap.avgRedrawsPerFrame },
								{ "estPassMsPerFrame", snap.avgLightCostUs / 1000.0 * snap.avgRedrawsPerFrame },
								{ "staticBakesTotal", snap.staticBakesTotal },
								{ "cellResetsTotal", snap.cellResetsTotal },
								{ "cullPoolDropsTotal", snap.cullPoolDropsTotal },
								{ "casterCullDropsTotal", snap.casterCullDropsTotal },
								{ "sleepSkips", snap.sleepSkips },
								{ "sleepSkipsTotal", snap.sleepSkipsTotal },
								{ "demandSkips", snap.demandSkips },
								{ "demandSkipsTotal", snap.demandSkipsTotal },
								{ "alphaGroupPeak", snap.alphaGroupPeak },
								{ "alphaGroupDrops", snap.alphaGroupDrops },
							} },
				{ "demandAudit", json{
									 { "frustumCandidates", snap.frustumAuditCandidates },
									 { "frustumKeptSphereOut", snap.frustumAuditKeptOut },
									 { "frustumSuspects", snap.frustumAuditSuspects },
									 { "slotted", snap.demandSlotted },
									 { "zero", snap.demandZero },
									 { "subTap", snap.demandSubTap },
									 { "skipEligible", snap.demandSkipEligible },
									 { "swapIn", snap.demandSwapIn },
									 { "swapInAboveEps", snap.demandSwapInAboveEps },
									 { "redrawsSaved", snap.demandRedrawsSaved },
									 { "budgetSaturated", snap.demandBudgetSaturated },
									 { "phase1Enabled", snap.demandPhase1Enabled },
									 { "skipActive", snap.demandSkipActive },
									 { "skipEligibleTotal", snap.demandSkipEligibleTotal },
									 { "swapInTotal", snap.demandSwapInTotal },
									 { "redrawsSavedTotal", snap.demandRedrawsSavedTotal },
								 } },
				{ "redrawStall", json{
									 { "stallMax", snap.stallMax },
									 { "stallWorstSlot", snap.stallWorstSlot },
									 { "demandRatio", snap.demandRatio },
								 } },
			};
		}
		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "state", "shadercache", "profiler", "shadows" }) } };	}

	/**
	 * @brief Handles DevBench inspection requests for plugin state, profiler metrics, and shader cache status.
	 */
	void InspectToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler(&BuildInspectResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Dispatches shader cache operations (clear or deleteDisk) to the main thread.
	 *
	 * Validates that the shader cache and task interface are available, then enqueues
	 * the requested operation on the main thread. Returns immediately with a queued status
	 * or an error if preconditions are not met.
	 *
	 * @param a_args JSON object containing an optional "action" field ("clear" or "deleteDisk").
	 * @return JSON object with `{ action, queued, enqueued_at_frame, note }` on success,
	 *         or `{ error, ... }` if the shader cache is unavailable, task interface is unavailable,
	 *         or action is unrecognized.
	 */

	json BuildShadercacheResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		auto* cache = globals::shaderCache;
		if (!cache)
			return json{ { "error", "shader cache unavailable" } };
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		const uint frame = EnqueuedFrame();

		// Mutating cache ops touch the live ShaderCache (and, for deleteDisk, the filesystem)
		// — marshal to the main thread. Recompiles are observable via inspect(kind=shadercache)
		// + the communityshaders.shaderRecompiled event. NOTE clear vs deleteDisk: clear only drops
		// the in-memory maps, so with the disk cache enabled shaders reload from Data/ShaderCache
		// rather than recompiling — only deleteDisk guarantees a cold recompile.
		if (action == "clear") {
			task->AddTask([cache]() { cache->Clear(); });
			return json{ { "action", "clear" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "in-memory cache dropped; shaders reload from the disk cache if present, else recompile (use deleteDisk to force a cold recompile)" } };
		}
		if (action == "deleteDisk") {
			// Delete on disk AND drop the in-memory cache — otherwise existing variants keep
			// serving from memory and the promised full recompile never happens (mirrors
			// PerformClearShaderCache and the ShaderCache invalidation path).
			task->AddTask([cache]() {
				cache->DeleteDiskCache();
				cache->Clear();
			});
			return json{ { "action", "deleteDisk" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "on-disk + in-memory shader cache cleared; a full recompile follows (cold-compile benchmark)" } };
		}
		if (action == "activeOnly") {
			// Mirrors the in-game "smart clear" button's ActiveOnly scope: only evicts
			// shaders actually on screen across two capture windows, exposed here so that
			// scope (CompilationSet::Forget's re-arm path) is exercisable without the UI.
			task->AddTask([cache]() { cache->BeginActiveShaderCapture(); });
			return json{ { "action", "activeOnly" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "scoped (smart) clear started; captures on-screen shaders over two windows, then evicts+recompiles just those (see inspect(kind=shadercache) and the shaderRecompiled event)" } };
		}
		if (action == "backgroundCompile") {
			// Same atomic the in-game "Skip Compilation" hotkey flips (Menu.cpp);
			// unblocks XSEPlugin.cpp's boot-wait loop on its next check.
			cache->backgroundCompilation = true;
			return json{ { "action", "backgroundCompile" }, { "backgroundCompilation", true } };
		}
		if (action == "acceptRebuild") {
			// Mirrors the in-game held-cache prompt's "rebuild" button (HomePageRenderer.cpp):
			// discards the held cache's stale-feature blobs and rebuilds for the current setup.
			task->AddTask([cache]() { cache->AcceptCacheRebuild(); });
			return json{ { "action", "acceptRebuild" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "accepted the feature-set change; disk cache rebuilding for the current setup, see inspect(kind=shadercache)" } };
		}
		if (action == "restorePrevious") {
			// Mirrors the in-game held-cache prompt's "restore previous" button;
			// only takes effect after a restart.
			task->AddTask([cache]() { cache->RestorePreviousDiskCache(); });
			return json{ { "action", "restorePrevious" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "restore requires compilation to be idle and a compatible previous cache; check CommunityShaders.log or inspect(kind=shadercache).featureSetRevertPending for the outcome, then restart to load it" } };
		}
		return json{ { "error", "unknown action (clear|deleteDisk|activeOnly|backgroundCompile|acceptRebuild|restorePrevious)" }, { "action", action } };
	}

	/**
	 * @brief Processes DevBench requests for shader cache operations.
	 */
	void ShadercacheToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler(&BuildShadercacheResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds a JSON response for a capture request.
	 *
	 * Processes RenderDoc or screenshot capture operations based on the `kind` parameter.
	 * Validates feature availability and queues the capture on the main thread.
	 *
	 * @param a_args JSON object containing `kind` (required) and optional `frames` for RenderDoc.
	 * @return JSON response indicating queued state or error details.
	 */

	json BuildCaptureResult(const json& a_args)
	{
		const std::string kind = a_args.value("kind", std::string{});
		if (kind.empty())
			return json{ { "error", "missing required parameter 'kind'" } };
		const uint frame = EnqueuedFrame();

		if (kind == "renderdoc") {
			uint32_t frameCount = 1;
			if (a_args.contains("frames") && a_args["frames"].is_number())
				frameCount = static_cast<uint32_t>(std::clamp(a_args["frames"].get<int>(), 1, 120));
			// All on the main thread: Feature::loaded is mutated by queued toggle tasks there,
			// and TriggerCapture invalidates RenderDoc's non-atomic capture-list cache the
			// UI/render thread reads.
			return RunOnMainThread([frameCount, frame]() -> json {
				auto* renderDoc = &globals::features::renderDoc;
				if (!renderDoc->loaded)
					return json{ { "error", "RenderDoc feature is not loaded" }, { "hint", "communityshaders.feature(action='list') shows RenderDoc.loaded" } };
				if (!renderDoc->IsAvailable())
					return json{ { "error", "RenderDoc API not available — attach RenderDoc or load the in-app DLL" } };
				if (frameCount == 1)
					renderDoc->TriggerCapture();
				else
					renderDoc->TriggerMultiFrameCapture(frameCount);
				return json{ { "queued", true }, { "kind", "renderdoc" }, { "frames", frameCount }, { "enqueued_at_frame", frame } };
			});
		}

		if (kind == "screenshot") {
			// loaded read on the main thread (toggle tasks mutate it); the request flag is atomic.
			return RunOnMainThread([frame]() -> json {
				auto* shot = &globals::features::screenshotFeature;
				if (!shot->loaded)
					return json{ { "error", "Screenshot feature is not loaded" } };
				shot->captureRequested.store(true, std::memory_order_release);
				return json{ { "queued", true }, { "kind", "screenshot" }, { "enqueued_at_frame", frame } };
			});
		}

		if (kind == "shadowmaps") {
			// Atomic request flags serviced by the render thread's shadow pass;
			// everything lands under CommunityShaders/Captures. Default: one
			// whole-atlas DDS + manifest. With frames=N: a multi-frame recorder
			// (per-slot numeric state per frame; slot>=0 adds that light's
			// caster set per pass mode, and frames<=16 adds per-frame tile DDS).
			const uint32_t frames = a_args.value("frames", 0u);
			const int32_t slot = a_args.value("slot", -1);
			if (frames > 0) {
				ShadowCasterManager::RequestShadowFrameRecord(frames, slot);
				return json{ { "queued", true }, { "kind", "shadowmaps" }, { "frames", frames },
					{ "slot", slot }, { "enqueued_at_frame", frame },
					{ "note", "recorder armed; scm_frames_<N>.json (and scm_rec_slot<S>_f<N>.dds when slot>=0, frames<=16) under CommunityShaders/Captures at completion; watch the log" } };
			}
			ShadowCasterManager::RequestAtlasDump();
			return json{ { "queued", true }, { "kind", "shadowmaps" }, { "enqueued_at_frame", frame },
				{ "note", "written by the next shadow pass to Data/SKSE/Plugins/CommunityShaders/Captures (atlas mode only); watch the log for the path" } };
		}

		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "renderdoc", "screenshot", "shadowmaps" }) } };
	}

	/**
	 * @brief Processes capture requests for RenderDoc and screenshot operations.
	 *
	 * DevBench tool handler that triggers RenderDoc frame captures or screenshot
	 * captures based on the provided `kind` parameter.
	 */
	void CaptureToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler(&BuildCaptureResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds a JSON response for global settings operations.
	 *
	 * Enqueues a main-thread task to perform the specified action on the global Twisted Shaders
	 * configuration. Returns immediately with queuing status and frame information.
	 *
	 * @param a_args JSON object containing an "action" field: `save`, `load`, or `reset`.
	 * @return JSON object with `action`, `queued`, and `enqueued_at_frame` on success;
	 *         `error` and optionally `action` on validation failure.
	 */

	json BuildSettingsResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action.empty())
			return json{ { "error", "missing required parameter 'action'" } };
		auto* state = globals::state;
		if (!state)
			return json{ { "error", "State singleton unavailable" } };
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		const uint frame = EnqueuedFrame();

		// State::Save/Load read and write the on-disk USER config and touch every feature's
		// settings; both must run on the main thread for the same reason feature(set) does.
		// Contain failures inside the task: RunHandler's guard no longer applies once this runs
		// on SKSE's queue, so a malformed config / Save|Load throw would unwind on the game
		// thread after we already replied "queued". Degrade to a logged error instead.
		if (action == "save") {
			task->AddTask([state]() {
				try {
					state->Save(State::ConfigMode::USER);
					logger::info("DevBenchBridge: settings(save) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(save) failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(save) failed (unknown)");
				}
			});
			return json{ { "action", "save" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		if (action == "load") {
			task->AddTask([state]() {
				try {
					state->Load(State::ConfigMode::USER, /*allowReload=*/true);
					logger::info("DevBenchBridge: settings(load) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(load) failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(load) failed (unknown)");
				}
			});
			return json{ { "action", "load" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		if (action == "reset") {
			// Restore every feature to its defaults, then persist. Mirrors what the UI's
			// global reset does: per-feature RestoreDefaultSettings followed by a Save.
			task->AddTask([state]() {
				for (auto* f : Feature::GetFeatureList()) {
					try {
						f->RestoreDefaultSettings();
					} catch (const std::exception& e) {
						logger::error("DevBenchBridge: settings(reset) {} threw: {}", f->GetShortName(), e.what());
					} catch (...) {
						logger::error("DevBenchBridge: settings(reset) {} threw (unknown)", f->GetShortName());
					}
				}
				try {
					state->Save(State::ConfigMode::USER);
					logger::info("DevBenchBridge: settings(reset) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(reset) save failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(reset) save failed (unknown)");
				}
			});
			return json{ { "action", "reset" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		return json{ { "error", "unknown action (save|load|reset)" }, { "action", action } };
	}

	/**
	 * @brief Processes DevBench settings tool requests (save, load, reset).
	 */
	void SettingsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler(&BuildSettingsResult, a_argsJson, a_sink, a_write);
	}
}

namespace DevBenchBridge
{
	/**
	 * @brief Registers Twisted Shaders tools with the DevBench API if available.
	 *
	 * Registers tools for feature management, engine state inspection, shader cache control,
	 * frame capture, and settings persistence, provided the DevBench interface is available.
	 */
	void Install()
	{
		auto* dvb = DevBenchAPI::GetDevBenchInterface001();
		if (!dvb) {
			logger::info("DevBenchBridge: devbench not present; CS tools not registered");
			return;
		}
		logger::info("DevBenchBridge: devbench build {} present — registering CS tools", dvb->GetBuildNumber());

		// Namespaced tool names — devbench's registry is shared across plugins, so bare
		// names ("feature", "inspect"…) could collide with devbench's own or another mod's.
		// Descriptors preserve the actions/kinds/inputSchema of CS's former embedded server
		// so existing MCP clients keep working under the new prefix.

		static constexpr const char* featureDesc =
			R"({"description":"All Twisted Shaders graphics-feature operations — enumerate, inspect settings, mutate settings, restore defaults, toggle on/off, read live diagnostics, read/write runtime-only debug flags. Action-dispatched. list: returns an array of {name,shortName,loaded,version,category,isCore,inMenu}; features with restart-gated settings also include restartFields:[{key,label,pending}]. get: params shortName, returns the SaveSettings blob (null if the feature has no override; set/reset then no-op). set: params shortName, settings (object) — a partial blob merged over the current settings, so it MUST use the same shape get returns, including nested groups (e.g. LightLimitFix's shadow settings live under settings.ShadowSettings.*, NOT at the top level). Keys the feature does not define are rejected with unknownKeys rather than silently ignored; call get first if unsure of the shape. Restart-gated keys (see list's restartFields) apply on the next launch, so verify with get rather than assuming a set took effect immediately. reset: params shortName, calls RestoreDefaultSettings. toggle: params shortName, enabled (boolean, OPTIONAL — omit to flip the current loaded state); flips Feature::loaded. diagnostics: params shortName, returns the feature's live runtime stats via GetDiagnostics (an empty object if the feature does not override it); use this instead of adding a new inspect kind for a new counter. runtimeGet: params shortName, returns the feature's live runtime-only debug flags via GetRuntimeFlags as {name: bool} (an empty object if the feature does not override it) — these are deliberately never persisted to SettingsUser.json (e.g. a debug instrumentation toggle that would otherwise cost every user extra GPU work on every load), so 'set' cannot reach them and they reset to their code default on every relaunch. runtimeSet: params shortName, name (string), value (boolean) — sets one flag via SetRuntimeFlag; fails with an error if the feature has no runtime flag by that name (call runtimeGet first to see valid names).","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["list","get","set","reset","toggle","diagnostics","runtimeGet","runtimeSet"]},"shortName":{"type":"string"},"settings":{"type":"object"},"enabled":{"type":"boolean"},"name":{"type":"string"},"value":{"type":"boolean"}}}})";
		dvb->RegisterTool("communityshaders.feature", featureDesc, &FeatureToolHandler, nullptr);

		static constexpr const char* inspectDesc =
			R"({"description":"Read non-feature Twisted Shaders engine state. Kind-dispatched; response is a JSON object. kind=state -> {plugin,frame_count}. kind=shadercache -> {compiling,completedTasks,totalTasks,failedTasks,currentFailedCount,diskHitTasks,digestDecidedTasks,digestComputeCount,digestComputeTimeUs,frame_count,diskCacheHeld,featureSetChanged,featureSetRevertPending,featureSetCacheBackedUp,previousDiskCacheAvailable,cacheMismatches,previousCacheMismatches} — digestDecidedTasks counts disk-cache validity checks resolved by the content-digest manifest rather than the mtime fallback; diskCacheHeld true means a feature-set mismatch (see cacheMismatches, each {kind,shortName,feature,detail,nowPresent}) is holding the whole disk cache this session, resolve with communityshaders.shadercache acceptRebuild or restorePrevious; previousDiskCacheAvailable/previousCacheMismatches describe the rollback slot a restorePrevious would swap back in. kind=profiler -> {totalGpuMs,totalCpuMs,frame_count,passes:[{name,gpuMs,gpuAvgMs,gpuP95Ms,gpuP99Ms,cpuMs,cpuAvgMs,gpuHistory:[...]}]}; optional filter param to match pass names. kind=shadows -> Light Limit Fix shadow-scheduler/atlas/demand diagnostics {valid,frame,total,chosen,excess,invalid*,slotsInUse,lights:[{ptr,reason}],slots:[...],classes,atlas,budget,demand:{skipActive,skipEligible,demandSkips,redrawsSaved,frustumCandidates,...},demandAudit}; demand carries the frustum/Hi-Z demand-scheduling telemetry (skips, saved redraws, stall counters) added with the demand scheduler; the scheduler fills this only while the settings menu is open or a dump was recently requested — calling this primes it, so if valid==false poll again after a frame.","readOnly":true,"inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["state","shadercache","profiler","shadows"]},"filter":{"type":"string"}},"required":["kind"]}})";
		dvb->RegisterTool("communityshaders.inspect", inspectDesc, &InspectToolHandler, nullptr);

		static constexpr const char* shadercacheDesc =
			R"({"description":"Manage Twisted Shaders' compiled shader cache. clear, deleteDisk, activeOnly, acceptRebuild, and restorePrevious are queued onto the main thread, fire-and-forget. backgroundCompile is an immediate atomic state change made on the calling (devbench listener) thread. clear: drop the IN-MEMORY cache only; with the disk cache enabled shaders reload from Data/ShaderCache rather than recompiling, so this does NOT guarantee a recompile. deleteDisk: delete the on-disk cache AND drop the in-memory cache, forcing a full cold recompile (use this for compile benchmarks). activeOnly: the in-game 'smart clear' -- captures whatever shaders are on screen over two windows, then evicts+recompiles just those (needs something rendering; a menu-only screen may capture nothing). backgroundCompile: skip the boot-time wait for the FULL eager compile queue to drain -- same effect as the in-game 'Skip Compilation' hotkey. Compilation keeps running in the background afterward (fewer threads, so it doesn't starve gameplay), but the game becomes playable/scriptable immediately. For a benchmark harness: call this once right after launch, then drive one throwaway replay to demand-compile just that scene's own shaders before the timed run, instead of waiting out every permutation the whole install could ever need (can be 20-30 minutes on a large AIO modlist). Watch progress via communityshaders.inspect kind=shadercache and the communityshaders.shaderRecompiled event. acceptRebuild: when a feature-set change is holding the disk cache (see inspect(kind=shadercache).diskCacheHeld/cacheMismatches), accept it and rebuild for the current setup -- mirrors the in-game prompt's 'rebuild' button. restorePrevious: swap the rollback slot (the pre-change cache) back into the active slot -- mirrors the in-game prompt's 'restore previous' button; requires compilation to be idle, only takes effect after a restart, check inspect(kind=shadercache).featureSetRevertPending or the log for the outcome. Read-only status (including rollback/backup-slot state) is communityshaders.inspect kind=shadercache.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["clear","deleteDisk","activeOnly","backgroundCompile","acceptRebuild","restorePrevious"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.shadercache", shadercacheDesc, &ShadercacheToolHandler, nullptr);

		static constexpr const char* captureDesc =
			R"({"description":"Trigger a frame capture on the next render. Kind-dispatched. kind=renderdoc: RenderDoc multi-frame capture via the in-app API, honors frames (1-120, default 1); RenderDoc must be attached/loaded (check communityshaders.feature list for RenderDoc.loaded). kind=screenshot: lossless screenshot via the Screenshot feature; frames is ignored. kind=shadowmaps: writes the shadow atlas depth texture (DDS) + slot-manifest JSON to Data/SKSE/Plugins/CommunityShaders/Captures on the next shadow pass (atlas mode only): ground truth for tile contents without a RenderDoc attach. Fire-and-forget — no artifact path is returned synchronously.","inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["renderdoc","screenshot","shadowmaps"]},"frames":{"type":"number"}},"required":["kind"]}})";
		dvb->RegisterTool("communityshaders.capture", captureDesc, &CaptureToolHandler, nullptr);

		static constexpr const char* settingsDesc =
			R"({"description":"Save, load, or reset the GLOBAL Twisted Shaders user configuration (Data/SKSE/Plugins/CommunityShaders/*.json). Action-dispatched, all fire-and-forget on the main thread. save: persist current settings (State::Save). load: re-read settings from disk and apply (State::Load). reset: restore every feature to its defaults then persist. Use after communityshaders.feature set/reset to make changes durable, or to roll an A/B session back to the saved baseline.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["save","load","reset"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.settings", settingsDesc, &SettingsToolHandler, nullptr);
	}
}

#else

namespace DevBenchBridge
{
	/**
 * @brief Registers Twisted Shaders tools with the DevBench bridge if available.
 *
 * When the DevBench interface is present, registers tool handlers for feature management,
 * inspection, shader caching, capture operations, and settings persistence.
 * If DevBench is unavailable, no action is taken.
 */
void Install() {}  // inert until built with DEVBENCH_BRIDGE_ENABLED
}

#endif
