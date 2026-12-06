// drive_spin_proof.cpp -- a drive must sleep while its transaction is in flight, even with datagrams queued.
//
// netphysd's loop watches the completion eventfd, the UDP socket and the discovery listener. A drive does
// not service UDP, so a datagram that arrives during one stays queued. The proof opens the loop as netphysd
// does, queues a datagram on its UDP socket, and drives a task whose completion is signalled 40 ms later
// from another thread, as the fdb network thread signals an FDBFuture. It checks:
//   - each drive wakes at most WAKEUP_BUDGET times (a drive that waits on the UDP socket wakes thousands);
//   - the datagram is still queued after the drive, and the main loop's wait reports it at once, so the
//     next loop turn serves it exactly as before;
//   - planted control: a drive that waits on the main loop's set spins past the budget.
#include "fdbserver/netphys/NetphysDrive.h"

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <coroutine>
#include <cstdint>
#include <cstdio>
#include <netinet/in.h>
#include <optional>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr uint64_t WAKEUP_BUDGET = 4;
constexpr int DRIVES = 3;
constexpr auto COMPLETION_DELAY = std::chrono::milliseconds(40);

struct ProofTask {
	struct promise_type {
		std::optional<int> value;
		ProofTask get_return_object() { return ProofTask{ std::coroutine_handle<promise_type>::from_promise(*this) }; }
		std::suspend_always initial_suspend() noexcept { return {}; }
		std::suspend_always final_suspend() noexcept { return {}; }
		void return_value(int p_value) { value = p_value; }
		void unhandled_exception() {}
	};
	std::coroutine_handle<promise_type> handle;
	explicit ProofTask(std::coroutine_handle<promise_type> p_handle) : handle(p_handle) {}
	ProofTask(ProofTask const&) = delete;
	~ProofTask() { handle.destroy(); }
};

// Completes from another thread after COMPLETION_DELAY: queue the handle, then signal the eventfd, as
// netphysd's FutureAwaiter::onReady does on the fdb network thread.
struct DelayedCompletion {
	netphys::LoopState* loop;
	std::thread* signaller;
	bool await_ready() const { return false; }
	void await_suspend(std::coroutine_handle<> p_handle) {
		netphys::LoopState* target = loop;
		*signaller = std::thread([target, p_handle] {
			std::this_thread::sleep_for(COMPLETION_DELAY);
			target->ready.push_back(p_handle);
			uint64_t one = 1;
			ssize_t written = write(target->completionEventFd, &one, sizeof one);
			(void)written;
		});
	}
	void await_resume() const {}
};

ProofTask transaction(netphys::LoopState& r_loop, std::thread& r_signaller) {
	co_await DelayedCompletion{ &r_loop, &r_signaller };
	co_return 7;
}

int boundUdpSocket(sockaddr_in& r_address) {
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	r_address = {};
	r_address.sin_family = AF_INET;
	r_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof r_address;
	bind(fd, (sockaddr*)&r_address, sizeof r_address);
	getsockname(fd, (sockaddr*)&r_address, &length);
	return fd;
}

// One loop with a queued datagram, DRIVES drives; returns the most wakeups any drive took, or -1 on a fault.
int64_t worstDriveWakeups(bool p_driveOnLoopSet, bool& r_datagramServedNext) {
	netphys::LoopState loop;
	if (!netphys::openLoopState(loop))
		return -1;
	if (p_driveOnLoopSet)
		loop.driveEpollFd = loop.loopEpollFd; // the planted control: the drive waits where UDP is watched
	sockaddr_in address;
	int udp = boundUdpSocket(address);
	netphys::watchLoopFd(loop, udp);
	int sender = socket(AF_INET, SOCK_DGRAM, 0);
	sendto(sender, "x", 1, 0, (sockaddr*)&address, sizeof address);
	uint64_t worst = 0;
	for (int drive = 0; drive < DRIVES; drive++) {
		std::thread signaller;
		ProofTask task = transaction(loop, signaller);
		uint64_t before = loop.driveWakeups;
		int result = netphys::runToCompletion(loop, task, -1);
		signaller.join();
		if (result != 7)
			return -1;
		worst = std::max(worst, loop.driveWakeups - before);
	}
	// The datagram waited out every drive; the main loop's set reports it on its next wait.
	struct epoll_event events[8];
	int ready = epoll_wait(loop.loopEpollFd, events, 8, 0);
	r_datagramServedNext = false;
	for (int index = 0; index < ready; index++)
		r_datagramServedNext |= events[index].data.fd == udp;
	char byte;
	r_datagramServedNext &= recv(udp, &byte, 1, 0) == 1;
	close(sender);
	close(udp);
	netphys::closeLoopState(loop);
	return (int64_t)worst;
}

} // namespace

int main() {
	bool datagramServedNext = false, controlDatagramServedNext = false;
	int64_t worst = worstDriveWakeups(false, datagramServedNext);
	int64_t control = worstDriveWakeups(true, controlDatagramServedNext);
	std::printf("drive_spin_proof: worst drive woke %lld times (budget %llu); the queued datagram is %s on the "
	            "next loop turn; planted control (drive on the loop's set) woke %lld times\n",
	            (long long)worst,
	            (unsigned long long)WAKEUP_BUDGET,
	            datagramServedNext ? "served" : "NOT served",
	            (long long)control);
	bool pass = worst >= 0 && (uint64_t)worst <= WAKEUP_BUDGET && datagramServedNext;
	bool controlCaught = control < 0 || (uint64_t)control > WAKEUP_BUDGET;
	if (!controlCaught)
		std::printf("drive_spin_proof: the planted control stayed under the budget, so the proof cannot see a spin\n");
	return pass && controlCaught ? 0 : 1;
}
