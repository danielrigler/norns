#pragma once

#include <algorithm>
#include <cmath>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <lo/lo.h>

// receives messages for a UDP lo_server_thread.
// the thread of liblo wakes up every 10 ms, this one only when something arrives.
class OscThread {
  public:
    void start(lo_server_thread st) {
        server = lo_server_thread_get_server(st);
        stop_fd = eventfd(0, EFD_CLOEXEC);
        pthread_create(&tid, NULL, run, this);
    }

    void stop() {
        eventfd_write(stop_fd, 1);
        pthread_join(tid, NULL);
        close(stop_fd);
    }

  private:
    static void *run(void *p) {
        OscThread *self = static_cast<OscThread *>(p);
        struct pollfd fds[2] = {{lo_server_get_socket_fd(self->server), POLLIN, 0}, {self->stop_fd, POLLIN, 0}};
        while (!(fds[1].revents & POLLIN)) {
            const double delay = std::min(lo_server_next_event_delay(self->server), 1.0);
            poll(fds, 2, static_cast<int>(std::ceil(delay * 1000)));
            while (lo_server_recv_noblock(self->server, 0) > 0) {
            }
        }
        return NULL;
    }

    lo_server server;
    int stop_fd;
    pthread_t tid;
};
