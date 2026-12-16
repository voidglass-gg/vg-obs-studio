#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include <utility>

namespace wgc {

enum class CloseOrigin : uint64_t { Other, Free, ThreadStop, DeviceLoss, WindowLost, PollError, Rebuild, StartError, Count };
constexpr std::array<const char *, static_cast<size_t>(CloseOrigin::Count)> close_origin_names{
	"other", "capture.free", "thread.stop", "device.loss", "window.lost", "poll.error", "rebuild", "start.error"
};

enum class CloseStep : uint64_t {
	Retire, Worker, DelayBegin, DelayEnd, PoolClose, PoolRelease, SessionClose, SessionRelease,
	Device, Context, Dxgi, Inspectable, Factory, Interop, Access, Released, Count
};

constexpr std::array<const char *, static_cast<size_t>(CloseStep::Count)> close_step_names{
	"retire", "worker", "delay.begin", "delay.end", "pool.close", "pool.release", "session.close", "session.release",
	"device.release", "context.release", "dxgi.release", "inspectable.release",
	"factory.release", "interop.release", "access.release", "references.released"
};

// One record per preallocated slot. The retiring producer hands the only writer
// role to the worker through Retire. A slot cannot be reused until it is Free.
// Readers never wait for the worker or the queue, even inside a stalled Close.
class CloseWitness {
	static_assert(std::atomic<uint64_t>::is_always_lock_free);
	using Clock = uint64_t (*)() noexcept;
	Clock clock_ = nullptr;
	std::atomic<uint64_t> revision_{0}, ticket_{0}, generation_{0}, step_{0}, origin_{0};
	std::array<std::atomic<uint64_t>, close_step_names.size()> ticks_{};

public:
	struct Snapshot {
		uint64_t ticket = 0, generation = 0;
		CloseStep step = CloseStep::Retire;
		CloseOrigin origin = CloseOrigin::Other;
		std::array<uint64_t, close_step_names.size()> ticks{};
	};

	// Only before the next worker starts, after the previous Join.
	void Reset() noexcept { ticket_.store(0); }

	uint64_t Ticket() const noexcept { return ticket_.load(); }

	void Begin(uint64_t ticket, uint64_t generation, Clock clock, CloseOrigin origin = CloseOrigin::Other) noexcept
	{
		const auto now = clock();
		clock_ = clock;
		++revision_;
		ticket_.store(ticket);
		generation_.store(generation);
		origin_.store(static_cast<uint64_t>(origin));
		step_.store(0);
		for (auto &t : ticks_)
			t.store(0);
		ticks_[0].store(now);
		++revision_;
	}

	void Enter(CloseStep step) noexcept
	{
		const auto now = clock_();
		++revision_;
		ticks_[static_cast<size_t>(step)].store(now);
		step_.store(static_cast<uint64_t>(step));
		++revision_;
	}

	bool TryRead(Snapshot &out) const noexcept
	{
		// Sequentially consistent atomic fields keep an interrupted copy
		// race-free. Never return an old ticket with a new generation's steps.
		const auto before = revision_.load();
		if (before & 1)
			return false;
		Snapshot copy;
		copy.ticket = ticket_.load();
		copy.generation = generation_.load();
		copy.origin = static_cast<CloseOrigin>(origin_.load());
		copy.step = static_cast<CloseStep>(step_.load());
		for (size_t i = 0; i < ticks_.size(); ++i)
			copy.ticks[i] = ticks_[i].load();
		if (revision_.load() != before)
			return false;
		out = copy;
		return true;
	}
};

// Diagnostic only. Arm before Start, after any previous Join. A decimal ticket
// selects ONE retirement, even if a slot is reused. The delay is not configurable.
class CloseDelay {
	std::atomic<uint64_t> selected_{0}, applied_{0};

public:
	static constexpr uint32_t milliseconds = 6500;
	void Arm(bool observing, std::string_view text) noexcept
	{
		selected_.store(0);
		applied_.store(0);
		if (!observing || text.empty() || text.size() > 10 || text.front() == '0')
			return;
		uint64_t ticket = 0;
		for (char c : text) {
			if (c < '0' || c > '9')
				return;
			ticket = ticket * 10 + static_cast<unsigned>(c - '0');
		}
		if (ticket <= UINT32_MAX)
			selected_.store(ticket);
	}
	uint64_t Selected() const noexcept { return selected_.load(); }
	bool Applied() const noexcept { return applied_.load() != 0; }

	// The queue has already left its mutex before invoking the worker policy.
	template<class Wait> void BeforeClose(CloseWitness &witness, Wait wait) noexcept
	{
		static_assert(std::is_nothrow_invocable_v<Wait, uint32_t>);
		const auto target = Selected();
		if (!target || target != witness.Ticket() || applied_.exchange(1))
			return;
		witness.Enter(CloseStep::DelayBegin);
		wait(milliseconds);
		witness.Enter(CloseStep::DelayEnd);
	}
};

// Keep the moved owner local: destruction happens after Close, including the
// exception path. An absent resource produces neither marker.
template<class Ref, class Failure>
void CloseResource(Ref &resource, CloseWitness *witness, CloseStep close, CloseStep release, Failure failure) noexcept
{
	Ref owned = std::move(resource);
	resource = nullptr;
	if (owned) {
		if (witness)
			witness->Enter(close);
		try {
			owned.Close();
		} catch (...) {
			failure();
		}
		if (witness)
			witness->Enter(release);
	}
}

// Preserve the original move into an empty slot and the member-wise reset of
// the payload on the MTA. No extra COM reference and no explicit Release call.
template<class Ref, CloseStep Step> class ObservedRelease {
	static_assert(std::is_nothrow_move_assignable_v<Ref>);
	Ref ref_{nullptr};
	CloseWitness *witness_ = nullptr;

public:
	ObservedRelease() noexcept = default;
	void Take(Ref &&ref, CloseWitness *witness) noexcept
	{
		ref_ = std::move(ref);
		witness_ = witness;
	}
	ObservedRelease &operator=(ObservedRelease &&other) noexcept
	{
		if (witness_)
			witness_->Enter(Step);
		ref_ = std::move(other.ref_);
		if constexpr (Step == CloseStep::Access) {
			// Access is the final reference in window_close_bundle.
			if (witness_)
				witness_->Enter(CloseStep::Released);
		}
		witness_ = std::exchange(other.witness_, nullptr);
		return *this;
	}
};

} // namespace wgc
