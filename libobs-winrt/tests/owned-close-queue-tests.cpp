#include "../owned-close-queue.hpp"
#include "../close-witness.hpp"
#include "../border-access.hpp"
#include <atomic>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

using namespace std::chrono_literals;
static unsigned checks = 0;
static void Check(bool value, const char *message)
{
	++checks;
	if (!value)
		throw std::runtime_error(message);
}
struct State {
	std::mutex mutex;
	std::condition_variable changed;
	bool release = false;
	unsigned blocked_generation = 1;
	std::atomic<bool> init_ok{true}, mta_live{false}, affinity_error{false};
	std::atomic<unsigned> initialized{0}, uninitialized{0}, made{0}, released{0}, entered{0}, errors{0};
	std::thread::id worker;
	void Release()
	{
		{ std::lock_guard lock(mutex); release = true; }
		changed.notify_all();
	}
	bool WaitEntered()
	{
		std::unique_lock lock(mutex);
		return changed.wait_for(lock, 2s, [&] { return entered.load() > 0; });
	}
};
struct Resource {
	State *state;
	unsigned generation;
	Resource(State &owner, unsigned gen) : state(&owner), generation(gen) { ++state->made; }
	~Resource()
	{
		if (!state->mta_live || state->worker != std::this_thread::get_id())
			state->affinity_error = true;
		++state->released;
		state->changed.notify_all();
	}
};
struct Payload {
	std::shared_ptr<int> session_item;
	std::unique_ptr<Resource> session, pool, partial_reference;
	bool close_error = false;
};
struct Policy {
	State *state;
	bool Initialize() noexcept
	{
		++state->initialized;
		if (!state->init_ok)
			return false;
		state->worker = std::this_thread::get_id();
		state->mta_live = true;
		return true;
	}
	void Close(Payload &payload) noexcept
	{
		if (!state->mta_live || state->worker != std::this_thread::get_id())
			state->affinity_error = true;
		++state->entered;
		state->changed.notify_all();
		if (payload.session && payload.session->generation == state->blocked_generation) {
			std::unique_lock lock(state->mutex);
			state->changed.wait(lock, [&] { return state->release; });
		}
		// Match the production catch-and-release contract for a failed OS Close.
		if (payload.close_error)
			++state->errors;
	}
	void Uninitialize() noexcept
	{
		if (state->made != state->released)
			state->affinity_error = true;
		state->mta_live = false;
		++state->uninitialized;
	}
};
using Queue = wgc::OwnedCloseQueue<Payload, Policy, 32>;
struct Fixture {
	State state;
	Queue queue{Policy{&state}};
	struct Capture { Queue::Lease lease; Payload payload; };
	std::vector<Capture> captures;
	Fixture() { captures.reserve(80); }
	bool Create(unsigned generation, bool partial = false, bool close_error = false)
	{
		auto lease = queue.Reserve();
		if (!lease)
			return false; // Refusal precedes ALL resource construction.
		Payload payload;
		if (partial)
			payload.partial_reference = std::make_unique<Resource>(state, generation);
		else {
			payload.session = std::make_unique<Resource>(state, generation);
			payload.pool = std::make_unique<Resource>(state, generation);
		}
		payload.close_error = close_error;
		captures.push_back({std::move(lease), std::move(payload)});
		return true;
	}
	void Retire(size_t index)
	{
		auto &capture = captures.at(index);
		if (capture.lease)
			queue.Retire(capture.lease, [&](Payload &owned) noexcept { owned = std::move(capture.payload); });
	}
	void RetireAll() { for (size_t i = 0; i < captures.size(); ++i) Retire(i); }
	~Fixture()
	{
		state.Release(); RetireAll();
		queue.StopAndJoin(2s, [] {});
	}
};

static void BlockedCloseKeepsProducerAndControlResponsive()
{
	Fixture f;
	Check(!f.queue.Reserve(), "No admission before the worker MTA is initialized");
	Check(f.queue.Start(), "Worker MTA start confirmed");
	Check(f.Create(1), "First generation admitted");
	const auto first_ticket = f.captures[0].lease.ticket;
	f.Retire(0);
	Check(f.state.WaitEntered(), "Fake OS Close reached its controlled blocking point");
	auto graphics = std::async(std::launch::async, [&] {
		for (unsigned gen = 2; gen <= 32; ++gen)
			if (!f.Create(gen)) return false;
		return true;
	});
	auto control = std::async(std::launch::async, [&] {
		for (unsigned poll = 0; poll < 1000; ++poll)
			(void)f.queue.Snapshot();
		return true;
	});
	const bool graphics_ready = graphics.wait_for(2s) == std::future_status::ready;
	const bool control_ready = control.wait_for(2s) == std::future_status::ready;
	if (!graphics_ready || !control_ready) f.state.Release();
	Check(graphics.get() && graphics_ready, "Producer remains responsive while OS Close is blocked");
	Check(control.get() && control_ready, "Control polling remains responsive while OS Close is blocked");
	const auto counts = f.queue.Snapshot();
	Check(counts.live == 31 && counts.closing == 1 && counts.pending == 0, "Capacity counts live plus in-progress generations");
	const auto made = f.state.made.load();
	for (unsigned attempt = 0; attempt < 8; ++attempt)
		Check(!f.Create(100), "Burst overload refuses new generations without stale/live admission");
	Check(f.state.made == made, "No resource is constructed after capacity refusal");
	Check(f.state.released == 0, "No final reference is released on producer/control while Close is blocked");
	f.state.Release();
	{
		std::unique_lock lock(f.state.mutex);
		Check(f.state.changed.wait_for(lock, 2s, [&] { return f.state.released.load() >= 2; }), "Released Close returns its generation slot");
	}
	// Resource releases precede slot publication, so wait for actual admission.
	const auto deadline = std::chrono::steady_clock::now() + 2s;
	while (!f.Create(100) && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
	Check(f.captures.size() == 33 && f.captures.back().lease.ticket > first_ticket, "A fresh generation uses a new reservation, never retired proof");
	f.RetireAll();
	Check(f.queue.StopAndJoin(2s, [] {}), "Unblocked queue drains and joins within test bound");
	Check(!f.state.affinity_error && f.state.made == f.state.released && f.state.uninitialized == 1,
		"All final releases occur on initialized worker before MTA uninitialization");
}

static void WarningThresholdCannotAuthorizeUnload()
{
	Fixture f;
	Check(f.queue.Start() && f.Create(1), "Blocked-drain fixture starts");
	f.RetireAll(); Check(f.state.WaitEntered(), "Blocked drain entered");
	std::atomic<bool> warning{false}, returned{false};
	auto stopping = std::async(std::launch::async, [&] {
		const bool within = f.queue.StopAndJoin(30ms, [&] { warning = true; });
		returned = true; return within;
	});
	const auto deadline = std::chrono::steady_clock::now() + 2s;
	while (!warning && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
	const bool warned = warning;
	const bool stayed_owned = !returned && stopping.wait_for(0ms) != std::future_status::ready;
	const bool refused_restart = !f.queue.Start() && !f.queue.Reserve();
	f.state.Release();
	const bool within = stopping.get();
	Check(warned && stayed_owned, "Threshold callback does not return, unload, detach or report joined while Close is blocked");
	Check(refused_restart, "Stopping worker refuses creation/restart until the old worker is joined");
	Check(!within && returned && f.state.uninitialized == 1 && !f.state.affinity_error,
		"After release the owned join completes, with warning-threshold-exceeded reported honestly");
	Check(f.queue.Start(), "Video reset can start a new worker after the old join");
	Check(f.Create(2), "Rebuild admits a fresh generation after video reset");
	f.RetireAll(); Check(f.queue.StopAndJoin(2s, [] {}), "Second worker drains and joins");
	Check(f.state.initialized == 2 && f.state.uninitialized == 2 && f.state.made == f.state.released,
		"Repeated lifecycle has no stranded worker or reference");
	f.RetireAll(); // Residual source destruction after video stop must be inert.
	Check(!f.queue.Reserve(), "Residual cleanup never silently restarts a stopped worker");
}

static void FailedInitializationAndPartialCreation()
{
	Fixture f; f.state.init_ok = false;
	Check(!f.queue.Start() && !f.Create(1) && f.state.made == 0, "MTA initialization failure refuses admission before any resource");
	f.state.init_ok = true; f.state.blocked_generation = 999;
	Check(f.queue.Start(), "Failed initialization was joined and permits a clean retry");
	Check(f.Create(3, true), "A partially created generation retains its reserved slot");
	Check(f.Create(4, false, true), "OS Close-error fixture admitted");
	f.RetireAll(); Check(f.queue.StopAndJoin(2s, [] {}), "Partial creation and Close error both drain");
	Check(f.state.released == 3 && f.state.errors == 1 && !f.state.affinity_error,
		"Partial references and Close-error final releases stay on the worker, with no leaked reservation");
}

static void CaptureItemOutlivesWorkerClose()
{
	State state;
	wgc::OwnedCloseQueue<Payload, Policy, 1, std::shared_ptr<int>> queue{Policy{&state}};
	const auto owner = std::this_thread::get_id();
	std::atomic<unsigned> releases{0};
	std::atomic<bool> wrong_thread{false};
	auto new_item = [&] {
		return std::shared_ptr<int>(new int{}, [&](int *item) {
			delete item;
			if (std::this_thread::get_id() != owner)
				wrong_thread = true;
			(void)queue.Snapshot(); // Final release must run outside the queue mutex.
			++releases;
		});
	};
	Check(queue.Start(), "Worker starts for item ownership test");
	auto first = queue.Reserve();
	auto &first_item = queue.ResetOwnerReference(first);
	first_item = new_item();
	auto session = std::make_unique<Resource>(state, 1);
	queue.Retire(first, [&](Payload &p) noexcept {
		p.session = std::move(session);
		p.session_item = first_item;
	});
	const bool close_started = state.WaitEntered();
	queue.CollectOwnerReferences();
	const bool retained_while_closing = releases == 0;
	state.Release();
	const auto deadline = std::chrono::steady_clock::now() + 2s;
	auto second = queue.Reserve();
	while (!second && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::yield();
		second = queue.Reserve();
	}
	const bool reused_before_tick = static_cast<bool>(second);
	const bool retained_after_close = releases == 0;
	if (second) {
		auto &second_item = queue.ResetOwnerReference(second);
		second_item = new_item();
		queue.CollectOwnerReferences();
		queue.Retire(second, [](Payload &) noexcept {}); // Partial start, no session.
	}
	const bool released_on_reuse = releases == 1;
	const bool joined = queue.StopAndJoin(2s, [] {});
	const bool held_at_join = releases == 1;
	queue.CollectOwnerReferences();
	queue.CollectOwnerReferences();
	Check(close_started && retained_while_closing && retained_after_close,
	      "Session Close cannot perform the final release of its dispatcher-owned item");
	Check(reused_before_tick && released_on_reuse, "A reused slot releases only its completed predecessor");
	Check(joined && held_at_join && releases == 2 && !wrong_thread,
	      "Tick or shutdown releases each item exactly once on its creating dispatcher");
}

struct ConsentReply {
	enum class Status { Started, Completed, Canceled, Error } status = Status::Started;
	enum class Access { Denied, Allowed } access = Access::Denied;
	unsigned reads = 0;
	bool fail_results = false;
};
struct ConsentOperation {
	ConsentReply *reply;
	ConsentOperation(ConsentReply *value) : reply(value) {}
	explicit operator bool() const { return reply != nullptr; }
	auto Status() const { return reply->status; }
	auto GetResults() const
	{
		++reply->reads;
		if (reply->fail_results) throw std::runtime_error("results");
		return reply->access;
	}
};
struct BorderSession {
	mutable unsigned hides = 0;
	bool fail = false;
	void IsBorderRequired(bool required) const
	{
		if (fail || required) throw std::runtime_error("border");
		++hides;
	}
};

static void OptionalBorderConsent()
{
	wgc::BorderAccess<ConsentOperation> consent;
	BorderSession first, replacement;
	ConsentReply old, current;
	consent.Begin([&] { return &old; });
	consent.Poll(first);
	Check(!first.hides && !old.reads, "pending consent leaves the started session bordered");
	auto retired = consent.Retire();
	old.status = ConsentReply::Status::Completed;
	old.access = ConsentReply::Access::Allowed;
	consent.Poll(first);
	consent.Begin([&] { return &current; });
	consent.Poll(replacement);
	Check(retired && !old.reads && !first.hides && !replacement.hides, "late grant touches neither session");
	current.status = ConsentReply::Status::Completed;
	consent.Poll(replacement);
	Check(current.reads == 1 && !replacement.hides, "denial keeps capture bordered");
	for (auto status : {ConsentReply::Status::Error, ConsentReply::Status::Canceled}) {
		current.status = status;
		consent.Begin([&] { return &current; });
		consent.Poll(replacement);
	}
	consent.Begin([]() -> ConsentOperation { throw std::runtime_error("unavailable"); });
	consent.Poll(replacement);
	Check(current.reads == 1 && !replacement.hides, "unavailable, error and canceled consent are optional");
	current.status = ConsentReply::Status::Completed;
	current.access = ConsentReply::Access::Allowed;
	current.fail_results = true;
	consent.Begin([&] { return &current; });
	consent.Poll(replacement);
	Check(!replacement.hides, "failed result leaves border enabled");
	current.fail_results = false;
	replacement.fail = true;
	consent.Begin([&] { return &current; });
	consent.Poll(replacement);
	replacement.fail = false;
	consent.Poll(replacement);
	Check(!replacement.hides, "failed property update is contained");
	consent.Begin([&] { return &current; });
	consent.Poll(replacement);
	consent.Poll(replacement);
	Check(replacement.hides == 1 && !first.hides, "allowed live session hides border once");
}

namespace close_test {
using Step = wgc::CloseStep;
using Witness = wgc::CloseWitness;
static std::atomic<uint64_t> clock_ticks{0};
static uint64_t Tick() noexcept { return ++clock_ticks; }

struct State {
	Witness witness;
	Step blocked = Step::Retire;
	std::promise<void> reached, resume;
	bool matched = true;
	unsigned calls = 0, failures = 0;

	void Visit(Step step) noexcept
	{
		++calls;
		Witness::Snapshot s;
		if (blocked != Step::Retire && (!witness.TryRead(s) || s.step != step))
			matched = false;
		if (blocked == step) {
			reached.set_value();
			if (resume.get_future().wait_for(2s) != std::future_status::ready)
				matched = false;
		}
	}
};

struct Resource {
	State &state;
	Step release;
	Resource(State &s, Step step) : state(s), release(step) {}
	~Resource() { state.Visit(release); }
};
struct Ref {
	std::unique_ptr<Resource> value;
	Ref(std::nullptr_t = nullptr) noexcept {}
	explicit operator bool() const { return bool(value); }
	void Close()
	{
		if (value->release == Step::PoolRelease) {
			value->state.Visit(Step::PoolClose);
		} else {
			value->state.Visit(Step::SessionClose);
			throw std::runtime_error("controlled session exception");
		}
	}
};
struct Bundle {
	Witness *probe = nullptr;
	Ref pool, session;
	wgc::ObservedRelease<std::unique_ptr<Resource>, Step::Device> device;
	wgc::ObservedRelease<std::unique_ptr<Resource>, Step::Access> access;
};
struct Policy {
	State &state;
	bool Initialize() noexcept { return true; }
	void Uninitialize() noexcept {}
	void Close(Bundle &b) noexcept
	{
		if (b.probe) b.probe->Enter(Step::Worker);
		auto error = [&]() noexcept { ++state.failures; };
		wgc::CloseResource(b.pool, b.probe, Step::PoolClose, Step::PoolRelease, error);
		wgc::CloseResource(b.session, b.probe, Step::SessionClose, Step::SessionRelease, error);
	}
};

static void BlockedAt(Step target)
{
	State state;
	state.blocked = target;
	const bool enabled = target != Step::Retire;
	wgc::OwnedCloseQueue<Bundle, Policy, 1> queue{Policy{state}};
	auto pool = std::make_unique<Resource>(state, Step::PoolRelease);
	auto session = std::make_unique<Resource>(state, Step::SessionRelease);
	auto device = std::make_unique<Resource>(state, Step::Device);
	auto access = std::make_unique<Resource>(state, Step::Access);
	Check(queue.Start(), "Witness worker initialized");
	auto lease = queue.Reserve();
	const auto ticket = lease.ticket;
	auto *probe = enabled ? &state.witness : nullptr;
	const auto before = clock_ticks.load();
	if (probe) probe->Begin(ticket, 91, Tick);
	queue.Retire(lease, [&](Bundle &b) noexcept {
		b.probe = probe;
		b.pool.value = std::move(pool);
		b.session.value = std::move(session);
		b.device.Take(std::move(device), probe);
		b.access.Take(std::move(access), probe);
	});
	const bool entered = !enabled || state.reached.get_future().wait_for(2s) == std::future_status::ready;
	Witness::Snapshot waiting, done;
	bool observed = false;
	const bool timely = queue.StopAndJoin(enabled ? 10ms : 2s, [&] {
		observed = state.witness.TryRead(waiting);
		state.resume.set_value();
	});
	Check(entered && state.matched && state.calls == 6 && state.failures == 1,
	      "One close and release per resource, including a failed session Close");
	if (!enabled) {
		Check(timely && !observed && clock_ticks == before, "Disabled witness makes no clock reads");
		return;
	}
	Check(!timely && observed && waiting.ticket == ticket && waiting.generation == 91 && waiting.step == target &&
	      waiting.ticks[static_cast<size_t>(target)] > before && waiting.ticks.back() == 0,
	      "Warning snapshot identifies the currently blocked operation");
	Check(state.witness.TryRead(done) && done.step == Step::Released && done.ticks.back() > before,
	      "Only completed releases mark the bundle released");
}

static void SnapshotReuse()
{
	Witness witness;
	Witness::Snapshot row;
	witness.Begin(1, 21, Tick);
	witness.Enter(Step::Released);
	witness.Begin(2, 22, Tick);
	Check(witness.TryRead(row) && row.ticket == 2 && row.generation == 22 && row.ticks.back() == 0,
	      "Reusing a slot clears the previous ticket and steps");
	std::atomic<bool> done{false};
	auto producer = std::async(std::launch::async, [&] {
		for (uint64_t id = 3; id <= 4096; ++id) {
			witness.Begin(id, id + 20, Tick);
			witness.Enter(Step::Worker);
			witness.Enter(Step::Released);
		}
		done = true;
	});
	bool coherent = true;
	do {
		if (witness.TryRead(row))
			coherent &= row.ticket + 20 == row.generation && row.ticks[0] > 0 &&
				    ((row.step == Step::Released) == bool(row.ticks.back()));
	} while (!done);
	producer.get();
	Check(coherent && witness.TryRead(row) && row.ticket == 4096, "Concurrent snapshots never mix tickets");
	witness.Reset();
	Check(witness.TryRead(row) && row.ticket == 0, "Restart ignores earlier generations");
}
} // namespace close_test

int main()
{
	try {
		using Step = wgc::CloseStep;
		for (auto step : {Step::Retire, Step::PoolClose, Step::PoolRelease, Step::SessionClose,
				  Step::SessionRelease, Step::Device, Step::Access})
			close_test::BlockedAt(step);
		close_test::SnapshotReuse();
		OptionalBorderConsent();
		BlockedCloseKeepsProducerAndControlResponsive();
		WarningThresholdCannotAuthorizeUnload();
		FailedInitializationAndPartialCreation();
		CaptureItemOutlivesWorkerClose();
		std::cout << "Owned WGC Close: " << checks << " CPU checks PASS; no OBS, WinRT, GPU, window or capture\n";
		return 0;
	} catch (const std::exception &error) {
		std::cerr << "FAIL: " << error.what() << '\n'; return 1;
	}
}
