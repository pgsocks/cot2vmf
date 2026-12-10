#include "lattice_tick_engine.h"

#include "absl/cleanup/cleanup.h"
#include "absl/log/check.h"
#include "src/core/lib/event_engine/posix_engine/event_poller_posix_default.h"
#include "src/core/lib/event_engine/posix_engine/posix_endpoint.h"
#include "src/core/lib/iomgr/exec_ctx.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

namespace ee = grpc_event_engine::experimental;
using clock_type = std::chrono::steady_clock;
using task = absl::AnyInvocable<void()>;

static constexpr unsigned callbacks_per_poll = 16;

class tick_engine final : public ee::EventEngine, private ee::Scheduler {
	struct connection {
		ResolvedAddress peer;
		clock_type::time_point deadline;
		OnConnectCallback callback;
		ee::MemoryAllocator allocator;
		ee::PosixTcpOptions options;
		std::optional<ee::FileDescriptor> socket;
		int fd = -1;
	};

	using timer_key = std::pair<clock_type::time_point, intptr_t>;
	using timer_queue = std::map<timer_key, task>;
	using connection_queue = std::map<intptr_t, connection>;

	const pid_t owner_ = gettid();
	const std::shared_ptr<ee::PosixEventPoller> poller_ =
		ee::MakeDefaultPoller(this);
	std::mutex mutex_;
	std::deque<task> ready_;
	timer_queue timers_;
	std::map<intptr_t, timer_queue::iterator> timer_index_;
	connection_queue connects_;
	intptr_t last_id_ = 0;
	intptr_t last_polled_ = 0;
	size_t ticks_ = 0;
	size_t jobs_ = 0;
	size_t accepted_ = 0;
	bool prefer_timer_ = true;
	static thread_local tick_engine *active_;

	static clock_type::time_point Deadline(Duration delay)
	{
		const auto now = clock_type::now();
		const auto remaining = clock_type::time_point::max() - now;
		return now + std::min(std::max(delay, Duration::zero()),
			std::chrono::duration_cast<Duration>(remaining));
	}

	intptr_t NewId()
	{
		CHECK_LT(last_id_, std::numeric_limits<intptr_t>::max());
		return ++last_id_;
	}

	/* A missing result means that the connection remains in progress.
	 * Advance one connection per poll and rotate through the queue.
	 */
	std::optional<absl::Status> ProbeConnection(connection &conn)
	{
		if (clock_type::now() >= conn.deadline)
			return absl::DeadlineExceededError("loopback connect timed out");
		if (!conn.socket) {
			auto &os = poller_->posix_interface();
			auto socket = os.CreateAndPrepareTcpClientSocket(
				conn.options, conn.peer);
			if (!socket.ok())
				return socket.status();
			conn.socket.emplace(socket->sock);
			auto fd = os.GetFd(*conn.socket);
			if (!fd.ok())
				return absl::UnavailableError("invalid loopback socket");
			conn.fd = fd.value();
			const auto &mapped = socket->mapped_target_addr;
			if (connect(conn.fd, mapped.address(), mapped.size()) == 0)
				return absl::OkStatus();
			int error = errno;
			if (error == EINPROGRESS || error == EWOULDBLOCK ||
				error == EINTR)
				return std::nullopt;
			return absl::ErrnoToStatus(error, "loopback connect");
		}

		pollfd wait{conn.fd, POLLOUT, 0};
		int result = poll(&wait, 1, 0);
		if (result == 0 || (result < 0 && errno == EINTR))
			return std::nullopt;
		if (result < 0)
			return absl::ErrnoToStatus(errno, "poll loopback socket");

		int error = 0;
		socklen_t size = sizeof(error);
		if (getsockopt(conn.fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0)
			error = errno;
		return absl::ErrnoToStatus(error, "loopback connect");
	}

	void CloseConnection(const connection &conn)
	{
		if (conn.socket)
			poller_->posix_interface().Close(*conn.socket);
	}

	bool AdvanceConnection()
	{
		connection_queue::node_type pending;
		std::optional<absl::Status> status;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (connects_.empty())
				return false;
			auto it = connects_.upper_bound(last_polled_);
			if (it == connects_.end())
				it = connects_.begin();
			last_polled_ = it->first;
			status = ProbeConnection(it->second);
			if (!status)
				return false;
			pending = connects_.extract(it);
		}

		auto &conn = pending.mapped();
		if (!status->ok()) {
			CloseConnection(conn);
			conn.callback(std::move(*status));
			return true;
		}

		auto *handle = poller_->CreateHandle(*conn.socket, "lattice-tick",
			poller_->CanTrackErrors());
		std::unique_ptr<Endpoint> endpoint = ee::CreatePosixEndpoint(
			handle, nullptr, shared_from_this(),
			std::move(conn.allocator), conn.options);
		++accepted_;
		conn.callback(std::move(endpoint));
		return true;
	}

	task TakeTask()
	{
		std::lock_guard<std::mutex> lock(mutex_);
		auto timer = timers_.begin();
		const bool due = timer != timers_.end() &&
			timer->first.first <= clock_type::now();
		if (due && (prefer_timer_ || ready_.empty())) {
			prefer_timer_ = false;
			timer_index_.erase(timer->first.second);
			task callback = std::move(timer->second);
			timers_.erase(timer);
			return callback;
		}
		if (ready_.empty())
			return {};
		prefer_timer_ = true;
		task callback = std::move(ready_.front());
		ready_.pop_front();
		return callback;
	}

public:
	tick_engine()
	{
		CHECK(poller_);
	}

	~tick_engine() override
	{
		for (const auto &entry : connects_)
			CloseConnection(entry.second);
	}

	void Run(task callback) override
	{
		std::lock_guard<std::mutex> lock(mutex_);
		ready_.push_back(std::move(callback));
	}

	void Run(Closure *closure) override
	{
		Run([closure]() { closure->Run(); });
	}

	TaskHandle RunAfter(Duration delay, task callback) override
	{
		auto deadline = Deadline(delay);
		std::lock_guard<std::mutex> lock(mutex_);
		intptr_t id = NewId();
		auto [it, inserted] = timers_.emplace(timer_key{deadline, id},
			std::move(callback));
		CHECK(inserted);
		timer_index_.emplace(id, it);
		return {{id, 0}};
	}

	TaskHandle RunAfter(Duration delay, Closure *closure) override
	{
		return RunAfter(delay, [closure]() { closure->Run(); });
	}

	bool Cancel(TaskHandle handle) override
	{
		/* Destroy the closure outside the lock. Its destructor can call
		 * back into the engine.
		 */
		timer_queue::node_type discarded;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			auto it = timer_index_.find(handle.keys[0]);
			if (it == timer_index_.end())
				return false;
			discarded = timers_.extract(it->second);
			timer_index_.erase(it);
		}
		return true;
	}

	bool IsWorkerThread() override
	{
		return active_ == this;
	}

	absl::StatusOr<std::unique_ptr<Listener>> CreateListener(
		Listener::AcceptCallback, absl::AnyInvocable<void(absl::Status)>,
		const ee::EndpointConfig &,
		std::unique_ptr<ee::MemoryAllocatorFactory>) override
	{
		return absl::UnimplementedError("fixture client only");
	}

	absl::StatusOr<std::unique_ptr<DNSResolver>> GetDNSResolver(
		const DNSResolver::ResolverOptions &) override
	{
		return absl::UnimplementedError("fixture uses numeric IPv4");
	}

	ConnectionHandle Connect(OnConnectCallback callback,
		const ResolvedAddress &peer, const ee::EndpointConfig &config,
		ee::MemoryAllocator allocator, Duration timeout) override
	{
		if (peer.size() != sizeof(sockaddr_in) ||
			peer.address()->sa_family != AF_INET ||
			reinterpret_cast<const sockaddr_in *>(peer.address())
				->sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
			Run([callback = std::move(callback)]() mutable {
				callback(absl::InvalidArgumentError(
					"fixture requires IPv4 loopback"));
			});
			return ConnectionHandle::kInvalid;
		}
		connection conn{peer, Deadline(timeout), std::move(callback),
			std::move(allocator), ee::TcpOptionsFromEndpointConfig(config),
			std::nullopt};
		std::lock_guard<std::mutex> lock(mutex_);
		intptr_t id = NewId();
		connects_.emplace(id, std::move(conn));
		return {{id, 0}};
	}

	bool CancelConnect(ConnectionHandle handle) override
	{
		connection_queue::node_type discarded;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			discarded = connects_.extract(handle.keys[0]);
		}
		if (discarded.empty())
			return false;
		CloseConnection(discarded.mapped());
		return true;
	}

	void Step()
	{
		CHECK_EQ(gettid(), owner_);
		CHECK(active_ == nullptr);
		active_ = this;
		absl::Cleanup clear_active = []() { active_ = nullptr; };
		grpc_core::ExecCtx context;
		++ticks_;
		poller_->Work(Duration::zero(), []() {});
		const unsigned connected = AdvanceConnection() ? 1 : 0;
		jobs_ += connected;
		for (unsigned i = connected; i < callbacks_per_poll; ++i) {
			auto callback = TakeTask();
			if (!callback)
				return;
			++jobs_;
			callback();
		}
	}

	bool Report()
	{
		CHECK_EQ(gettid(), owner_);
		std::lock_guard<std::mutex> lock(mutex_);
		fprintf(stderr, "EventEngine owner_tid=%d ticks=%zu jobs=%zu "
			"connections=%zu other_tick_threads=0 ready=%zu "
			"timers=%zu pending_connections=%zu\n", owner_, ticks_,
			jobs_, accepted_, ready_.size(), timers_.size(),
			connects_.size());
		return ready_.empty() && timers_.empty() && connects_.empty();
	}
};

thread_local tick_engine *tick_engine::active_;
static std::mutex driver_mutex;
static std::weak_ptr<tick_engine> driver;

static std::shared_ptr<tick_engine> lock_driver()
{
	std::lock_guard<std::mutex> lock(driver_mutex);
	return driver.lock();
}

std::shared_ptr<ee::EventEngine> lattice_tick_engine_create()
{
	auto engine = std::make_shared<tick_engine>();
	std::lock_guard<std::mutex> lock(driver_mutex);
	CHECK(driver.expired());
	driver = engine;
	return engine;
}

void lattice_tick_engine_step()
{
	if (auto engine = lock_driver())
		engine->Step();
}

bool lattice_tick_engine_report()
{
	auto engine = lock_driver();
	return engine && engine->Report();
}
