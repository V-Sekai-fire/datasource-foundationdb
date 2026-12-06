/*
 * NetphysDrive.h - netphysd's event loop state and the drive that runs one transaction to completion on it.
 *
 * An FDBFuture callback, fired on the fdb network thread, pushes the suspended coroutine handle onto `ready`
 * and signals `completionEventFd`; the loop thread drains the queue and resumes each handle. The main loop
 * waits on `loopEpollFd` (the eventfd, the UDP socket, the discovery listener); a drive waits on
 * `driveEpollFd`. The Flow port of the owner loop replaces this file whole.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSDRIVE_H
#define FDBSERVER_NETPHYS_NETPHYSDRIVE_H
#pragma once

#include <coroutine>
#include <cstdint>
#include <deque>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace netphys {

struct LoopState {
	int completionEventFd = -1;
	int loopEpollFd = -1;
	int driveEpollFd = -1;
	std::deque<std::coroutine_handle<>> ready;
	uint64_t driveWakeups = 0; // epoll_wait returns inside drives, the spin's measure
};

// Create the eventfd and the epoll set the main loop waits on; watchLoopFd adds its sockets to that set.
inline bool openLoopState(LoopState& r_loop) {
	r_loop.completionEventFd = eventfd(0, EFD_NONBLOCK);
	r_loop.loopEpollFd = epoll_create1(0);
	if (r_loop.completionEventFd < 0 || r_loop.loopEpollFd < 0)
		return false;
	struct epoll_event registration{};
	registration.events = EPOLLIN;
	registration.data.fd = r_loop.completionEventFd;
	epoll_ctl(r_loop.loopEpollFd, EPOLL_CTL_ADD, r_loop.completionEventFd, &registration);
	// A drive waits on the eventfd alone. The UDP socket is level-triggered and a drive leaves it unread,
	// so a drive that waited on the loop's set would spin on a queued datagram until its commit landed.
	r_loop.driveEpollFd = epoll_create1(0);
	if (r_loop.driveEpollFd < 0)
		return false;
	epoll_ctl(r_loop.driveEpollFd, EPOLL_CTL_ADD, r_loop.completionEventFd, &registration);
	return true;
}

inline void watchLoopFd(LoopState& r_loop, int p_fd) {
	struct epoll_event registration{};
	registration.events = EPOLLIN;
	registration.data.fd = p_fd;
	epoll_ctl(r_loop.loopEpollFd, EPOLL_CTL_ADD, p_fd, &registration);
}

inline void closeLoopState(LoopState& r_loop) {
	if (r_loop.driveEpollFd >= 0 && r_loop.driveEpollFd != r_loop.loopEpollFd)
		close(r_loop.driveEpollFd);
	close(r_loop.loopEpollFd);
	close(r_loop.completionEventFd);
}

// Drive one root task to completion on the loop thread: resume it, then pump fdb completions until it
// finishes. UDP is not serviced during a drive; inbound datagrams queue in the socket buffer and the next
// loop turn drains them. Task is CTask<T> or any coroutine task with the same handle and promise shape.
template <class T, class Task>
T runToCompletion(LoopState& r_loop, Task& r_task, T p_onTimeout) {
	r_task.handle.resume();
	struct epoll_event events[8];
	while (!r_task.handle.done()) {
		int ready = epoll_wait(r_loop.driveEpollFd, events, 8, 5000);
		r_loop.driveWakeups++;
		if (ready <= 0) {
			return p_onTimeout;
		}
		uint64_t drained = 0;
		ssize_t got = read(r_loop.completionEventFd, &drained, sizeof drained);
		(void)got;
		while (!r_loop.ready.empty()) {
			std::coroutine_handle<> next = r_loop.ready.front();
			r_loop.ready.pop_front();
			next.resume();
		}
	}
	if (r_task.handle.promise().value.has_value()) {
		return *r_task.handle.promise().value;
	}
	return p_onTimeout;
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSDRIVE_H
