#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <syslog.h>
#include <fcntl.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <pthread.h>
#include <sys/queue.h>
#include <time.h>
#include <sys/file.h>
#include <stdint.h>
#include <sys/select.h>
#include <sys/stat.h>

#define PORT 9000
#define PORT_STR "9000"
#define BACKLOG 5 /* max number of contemporary connections */ 
#define FILE_PATH "/var/tmp/aesdsocketdata"
#define LOCK_FILE "/tmp/aesdsocket.lock"
#define LOCK_WAIT_TIME 15 // Maximum wait time in seconds
#define LOCK_RETRY_INTERVAL 1 // Retry interval in seconds

/*
 * The signal handler only sets stop; the main thread performs all shutdown work.
 * file_mutex serializes complete client messages and timer records.
 * thread_mutex protects each client's descriptor and completion flag, while the
 * main thread alone owns and modifies the singly linked list of client threads.
 * timer_mutex and timer_cond coordinate the timer thread's shutdown.
 */
volatile sig_atomic_t stop = 0; /* Signal handler's request for the main loop to stop. */
pthread_mutex_t file_mutex = PTHREAD_MUTEX_INITIALIZER; /* Serializes data file writes. */
pthread_mutex_t thread_mutex = PTHREAD_MUTEX_INITIALIZER; /* Protects client state. */
pthread_mutex_t timer_mutex = PTHREAD_MUTEX_INITIALIZER; /* Protects timer_stopping. */
pthread_cond_t timer_cond; /* Monotonic-clock condition variable for timer shutdown. */
static int timer_stopping = 0; /* Requests that the timer thread exit. */

/*
 * write_all - Write all bytes of a record to an open file.
 * fd: file descriptor to write to.
 * data: first byte of the record.
 * length: number of bytes to write.
 * Returns 0 on success or -1 on failure with errno set.
 *
 * A successful write can consume fewer bytes than requested, and a signal can
 * interrupt it. Continue until the entire record has been written or an error
 * occurs. Callers hold file_mutex for the complete sequence of writes.
 */
static int write_all(int fd, const char *data, size_t length) {
    while (length > 0) {
        ssize_t written = write(fd, data, length); /* Bytes written by this call, or -1. */
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            if (written == 0) {
                errno = EIO;
            }
            return -1;
        }
        data += written;
        length -= (size_t)written;
    }
    return 0;
}

/*
 * append_message - Append a complete message and capture the response boundary.
 * fd: open data file descriptor.
 * message: newline-terminated message to append.
 * length: number of message bytes.
 * file_size: receives the file size after the append.
 * Returns 0 on success or -1 if the write or file stat fails.
 *
 * Append one complete newline-terminated message while excluding other client
 * and timer writes. Capture the resulting file size under the same lock: this
 * is the end of the response for this message, even if another thread appends
 * more data before the response is sent.
 */
static int append_message(int fd, const char *message, size_t length, off_t *file_size) {
    int result; /* Status returned to the caller. */
    pthread_mutex_lock(&file_mutex);
    result = write_all(fd, message, length);
    if (result == -1) {
        syslog(LOG_ERR, "Failed to write to file: %s", strerror(errno));
    } else {
        struct stat st; /* File metadata used to capture the response size. */
        if (fstat(fd, &st) == -1) {
            syslog(LOG_ERR, "Failed to stat data file: %s", strerror(errno));
            result = -1;
        } else {
            *file_size = st.st_size;
        }
    }
    pthread_mutex_unlock(&file_mutex);
    return result;
}

/*
 * send_file - Send a bounded snapshot of the data file to one client.
 * client_fd: connected client socket.
 * file_fd: data file descriptor to read.
 * file_size: exclusive end offset of the snapshot.
 * Returns 0 on success or -1 on a file read or socket send error.
 *
 * Send only the file contents included in the size captured at append time.
 * pread uses an explicit offset, and the mutex need not be held while a slow
 * client receives its response. Retry interrupted operations and partial sends;
 * MSG_NOSIGNAL lets a disconnected client produce an error instead of SIGPIPE.
 */
static int send_file(int client_fd, int file_fd, off_t file_size) {
    char buffer[1024]; /* File chunk currently being sent. */
    off_t offset = 0; /* Offset of the next file chunk to read. */
    while (offset < file_size) {
        size_t length = sizeof(buffer); /* Maximum bytes to read in this chunk. */
        if (file_size - offset < (off_t)length) {
            length = (size_t)(file_size - offset);
        }
        ssize_t bytes_read = pread(file_fd, buffer, length, offset); /* Bytes read, or -1. */
        if (bytes_read < 0 && errno == EINTR) {
            continue;
        }
        if (bytes_read <= 0) {
            if (bytes_read == 0) {
                errno = EIO;
            }
            syslog(LOG_ERR, "Failed to read data file: %s", strerror(errno));
            return -1;
        }
        size_t sent = 0; /* Bytes already sent from the current chunk. */
        while (sent < (size_t)bytes_read) {
            ssize_t count = send(client_fd, buffer + sent, (size_t)bytes_read - sent,
                                 MSG_NOSIGNAL); /* Bytes sent by this call, or -1. */
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                if (count == 0) {
                    errno = EIO;
                }
                syslog(LOG_ERR, "Failed to send data to client: %s", strerror(errno));
                return -1;
            }
            sent += (size_t)count;
        }
        offset += bytes_read;
    }
    return 0;
}

/*
 * One entry is allocated for each connection and stays in the list until its
 * joinable thread has been joined. The address is copied into the entry so it
 * remains valid when the main thread accepts another connection.
 */
typedef struct thread_info {
    pthread_t thread_id; /* Joinable worker's thread identifier. */
    int client_fd; /* Client socket, or -1 after the worker closes it. */
    struct sockaddr_storage client_addr; /* Copy of the connected client's address. */
    int completed; /* Set by the worker when its socket is closed. */
    SLIST_ENTRY(thread_info) entries; /* Link to the next client thread entry. */
} thread_info_t;

SLIST_HEAD(thread_list, thread_info) thread_head; /* Main thread's list of workers. */

/*
 * handle_signal - Request shutdown when a termination signal arrives.
 * signal: received signal number; the handler treats SIGINT and SIGTERM alike.
 * Returns nothing.
 */
void handle_signal(int signal) {
    /* Setting a sig_atomic_t flag is safe in a signal handler. */
    stop = 1;
}

/*
 * handle_client_thread - Process messages for one connected client.
 * arg: pointer to the client's thread_info entry.
 * Returns NULL after closing the connection and marking the worker complete.
 */
void* handle_client_thread(void* arg) {
    thread_info_t *thread_info = (thread_info_t*)arg; /* This worker's list entry. */
    int client_fd = thread_info->client_fd; /* Socket owned by this worker. */
    char client_ip[INET6_ADDRSTRLEN]; /* Printable address for logging. */
    struct sockaddr *client_addr = (struct sockaddr *)&thread_info->client_addr; /* Client address. */
    char buffer[1024]; /* Most recent chunk received from the socket. */
    ssize_t bytes_received; /* Bytes received by recv, zero on EOF, or -1 on error. */
    char *message = NULL; /* Accumulated bytes of the current unfinished message. */
    size_t message_len = 0; /* Number of bytes currently in message. */
    int file_fd = -1; /* Open data file descriptor, or -1 before opening. */

    // Log client IP address
    memset(client_ip, 0, sizeof(client_ip));    
    if (client_addr->sa_family == AF_INET) {
        inet_ntop(AF_INET, &((struct sockaddr_in *)client_addr)->sin_addr, client_ip, INET_ADDRSTRLEN);
    } else if (client_addr->sa_family == AF_INET6) {
        inet_ntop(AF_INET6, &((struct sockaddr_in6 *)client_addr)->sin6_addr, client_ip, INET6_ADDRSTRLEN);
    }
    syslog(LOG_INFO, "Accepted connection from %s", client_ip);

    // Open file to store received messages.
    file_fd = open(FILE_PATH, O_CREAT | O_APPEND | O_RDWR, 0644);
    if (file_fd == -1) {
        syslog(LOG_ERR, "Failed to open file: %s", strerror(errno));
        goto client_cleanup;
    }

    /*
     * TCP is a byte stream: a recv may contain part of a message, several
     * messages, or a mixture of both. Keep unfinished bytes in this client's
     * private buffer and append only after the terminating newline arrives.
     * This prevents another client's message or a timestamp from being written
     * between fragments of the same message.
     *
     * recv is a blocking function if no message arrives the thread sleeps until data is available.
     */
    while ((bytes_received = recv(client_fd, buffer, sizeof(buffer), 0)) > 0) {
        size_t offset = 0; /* Next unprocessed byte in the received buffer. */
        while (offset < (size_t)bytes_received) {
            /* Process through the next newline, or buffer the remaining bytes. */
            char *newline = memchr(buffer + offset, '\n', (size_t)bytes_received - offset); /* Record end ('\n'), if present. */
            size_t part_len = newline ? (size_t)(newline - (buffer + offset)) + 1
                                      : (size_t)bytes_received - offset; /* Bytes to append to message. */
            if (part_len > SIZE_MAX - message_len) {
                syslog(LOG_ERR, "Client message is too large");
                goto client_cleanup;
            }
            char *expanded = realloc(message, message_len + part_len); /* Resized message buffer. */
            if (expanded == NULL) {
                syslog(LOG_ERR, "Failed to allocate client message: %s", strerror(errno));
                goto client_cleanup;
            }
            message = expanded;
            memcpy(message + message_len, buffer + offset, part_len);
            message_len += part_len;
            offset += part_len;
            if (!newline) {
                continue;
            }
            off_t file_size; /* Snapshot boundary captured after appending the message. */
            if (append_message(file_fd, message, message_len, &file_size) == -1) {
                goto client_cleanup;
            }
            free(message);
            message = NULL;
            message_len = 0;

            if (send_file(client_fd, file_fd, file_size) == -1) {
                goto client_cleanup;
            }
        }
    }

    if (bytes_received == -1) {
        syslog(LOG_ERR, "Failed to receive data: %s", strerror(errno));
    }
    if (message_len > 0) {
        /* An unfinished record cannot be appended without merging later records. */
        syslog(LOG_INFO, "Discarding incomplete client message");
    }

    // Log client disconnection
    syslog(LOG_INFO, "Closed connection from %s", client_ip);

client_cleanup:
    free(message);
    if (file_fd != -1) {
        close(file_fd);
    }
    /*
     * Coordinate close with shutdown in the main thread. Mark the descriptor
     * invalid before releasing the mutex so shutdown cannot act on a descriptor
     * number that has since been reused for another connection.
     */
    pthread_mutex_lock(&thread_mutex);
    close(client_fd);
    thread_info->client_fd = -1;
    thread_info->completed = 1;
    pthread_mutex_unlock(&thread_mutex);
    return NULL;
}

/*
 * join_threads - Join workers and remove their entries from the list.
 * join_all: nonzero to join every worker, zero to join only completed workers.
 * Returns nothing; join errors are logged.
 *
 * During normal operation, join only workers that have marked themselves
 * complete. During shutdown, join every remaining worker after its socket has
 * been shut down. Never hold thread_mutex across pthread_join: a worker needs
 * that mutex to close its socket and mark itself complete.
 */
static void join_threads(int join_all) {
    thread_info_t *thread_info = SLIST_FIRST(&thread_head); /* Current list entry. */
    while (thread_info) {
        thread_info_t *next = SLIST_NEXT(thread_info, entries); /* Next entry before removal. */
        pthread_mutex_lock(&thread_mutex);
        int completed = thread_info->completed; /* Snapshot of the worker's completion flag. */
        pthread_mutex_unlock(&thread_mutex);
        if (join_all || completed) {
            int rc = pthread_join(thread_info->thread_id, NULL); /* Join result or error code. */
            if (rc != 0) {
                syslog(LOG_ERR, "Failed to join client thread: %s", strerror(rc));
            } else {
                /* Successfully joined the worker thread; remove it from the list and free its memory. */
                SLIST_REMOVE(&thread_head, thread_info, thread_info, entries);
                free(thread_info);
            }
        }
        thread_info = next;
    }
}

/*
 * stop_client_threads - Request shutdown of all active client connections.
 * Returns nothing; socket shutdown errors are logged.
 *
 * shutdown wakes workers blocked in recv or send without closing their
 * descriptors from another thread. Each worker remains responsible for close;
 * thread_mutex prevents a concurrent close or descriptor reuse during shutdown.
 * 
 * shutdown is a socket API call that disables both sending and receiving on 
 * a socket connection.
 */
static void stop_client_threads(void) {
    thread_info_t *thread_info; /* Current worker while traversing the list. */
    pthread_mutex_lock(&thread_mutex);
    SLIST_FOREACH(thread_info, &thread_head, entries) {
        if (thread_info->client_fd != -1 &&
            shutdown(thread_info->client_fd, SHUT_RDWR) == -1 && errno != ENOTCONN) {
            syslog(LOG_ERR, "Failed to shut down client socket: %s", strerror(errno));
        }
    }
    pthread_mutex_unlock(&thread_mutex);
}

/*
 * timer_thread - Periodically append timestamp records to the data file.
 * arg: unused thread argument.
 * Returns NULL when shutdown is requested or the timer encounters an error.
 *
 * Wait ten seconds before the first timestamp and between subsequent deadlines.
 * A monotonic clock controls the wait, while time() supplies wall-clock time for
 * the record. The process uses the initial C locale, so abbreviated weekday
 * and month names are the English names required by RFC 2822.
 * Timestamp records use the same file mutex as client messages.
 */
void* timer_thread(void* arg) {
    struct timespec next_wakeup; /* Absolute deadline for the next timestamp. */
    if (clock_gettime(CLOCK_MONOTONIC, &next_wakeup) == -1) {
        syslog(LOG_ERR, "Failed to get timer time: %s", strerror(errno));
        return NULL;
    }

    for (;;) {
        next_wakeup.tv_sec += 10;

        /* Recheck the stop predicate after wakeups, including spurious ones. */
        pthread_mutex_lock(&timer_mutex);
        int rc = 0; /* Result of the condition-variable wait. rc == 0 — 
                       the last condition variable wait succeeded without timing out*/
        /*  ts  rc 
             0   0   no request from main thread, timer not elapsed => spurious wakeup => stay in loop
             0   1   no request from main thread, timer elapsed => exit loop to write timestamp
             1   0   request from main thread, timer not elapsed => exit loop to stop
             1   1   request from main thread, timer elapsed => exit loop to stop
        */           
        while (!timer_stopping && rc == 0) {
            rc = pthread_cond_timedwait(&timer_cond, &timer_mutex, &next_wakeup);
        }
        int stopping = timer_stopping; /* Stop predicate copied while holding timer_mutex. */
        pthread_mutex_unlock(&timer_mutex);
        if (rc != 0 && rc != ETIMEDOUT) {
            syslog(LOG_ERR, "Failed to wait for timer: %s", strerror(rc));
            return NULL;
        }
        if (stopping) {
            break;
        }

        time_t now = time(NULL); /* Current calendar time for this record. */
        struct tm time_info; /* Local-time components used to format the record. */
        char timestamp[128]; /* Formatted timestamp record. */
        if (localtime_r(&now, &time_info) == NULL ||
            strftime(timestamp, sizeof(timestamp), "timestamp:%a, %d %b %Y %H:%M:%S %z\n",
                     &time_info) == 0) {
            syslog(LOG_ERR, "Failed to format timestamp");
            return NULL;
        }

        pthread_mutex_lock(&file_mutex);
        int file_fd = open(FILE_PATH, O_CREAT | O_APPEND | O_RDWR, 0644); /* Timestamp file descriptor. */
        if (file_fd == -1) {
            syslog(LOG_ERR, "Failed to open file for timestamp: %s", strerror(errno));
        } else {
            if (write_all(file_fd, timestamp, strlen(timestamp)) == -1) {
                syslog(LOG_ERR, "Failed to write timestamp to file: %s", strerror(errno));
            }
            close(file_fd);
        }
        pthread_mutex_unlock(&file_mutex);

    }
    return NULL;
}

/* ======================================================================================
 * daemonize - Fork and prepare the child to run independently.
 * Returns in the child; the parent exits successfully and setup errors exit
 * with failure.
 *
 * In daemon mode, fork after the listening socket is ready and before creating
 * any threads. The child creates a session and redirects standard streams;
 * the parent exits and the child continues with the inherited descriptors.
   -------------------------------------------------------------------------------------- */
void daemonize() {
    pid_t pid = fork(); /* Child PID > 0 in the parent, zero in the child, or -1 on error. */

    if (pid < 0) {
        syslog(LOG_ERR, "Failed to fork process: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }

    if (pid > 0) {
        // Parent process exits
        exit(EXIT_SUCCESS);
    }

    // Child process continues
    if (setsid() == -1) {
        syslog(LOG_ERR, "Failed to create new session: %s", strerror(errno));
        exit(EXIT_FAILURE);
    }

    // Redirect standard file descriptors to /dev/null
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);

    open("/dev/null", O_RDONLY); // stdin
    open("/dev/null", O_WRONLY); // stdout
    open("/dev/null", O_WRONLY); // stderr
}

/* ==========================================================================
 * setup_signal_handlers - Register SIGINT and SIGTERM handlers.
 * Sets up the signal action for graceful shutdown on SIGINT and SIGTERM.
 * Returns 0 on success or -1 on failure.
 * --------------------------------------------------------------------------
 */
static int setup_signal_handlers(void) {
    struct sigaction sa;
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGINT, &sa, NULL) == -1 || sigaction(SIGTERM, &sa, NULL) == -1) {
        syslog(LOG_ERR, "Failed to set up signal handlers: %s", strerror(errno));
        return -1;
    }

    return 0;
}

/* ==========================================================================
 * setup_server_socket - Create, configure, and prepare a listening socket.
 * Creates a TCP listening socket, enables SO_REUSEADDR, binds to the port
 * specified by PORT_STR, listens with the specified backlog, and sets the
 * socket to nonblocking mode to prevent indefinite delays in signal handling.
 * server_fd: pointer to receive the listening socket descriptor.
 * Returns 0 on success or -1 on failure (socket already closed).
 * --------------------------------------------------------------------------*/
static int setup_server_socket(int *server_fd) {
    /* Create a TCP socket for listening */
    *server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (*server_fd == -1) {
        syslog(LOG_ERR, "Failed to create socket: %s", strerror(errno));
        return -1;
    }

    /* SO_REUSEADDR is useful for debug test purposes, to reuse quickly the port
       that is otherwise kept reserved by OS for TIME_WAIT seconds */
    int opt = 1;
    if (setsockopt(*server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == -1) {
        syslog(LOG_ERR, "Failed to set socket options: %s", strerror(errno));
        close(*server_fd);
        return -1;
    }

    /* Look up address information for binding */
    struct addrinfo hints, *servinfo; /* hints for address lookup; servinfo points to linked list of results from getaddrinfo(). */
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC; // Allow IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM; // TCP socket (not UDP) we are buildiong a server that accepts connections
    hints.ai_flags = AI_PASSIVE; // use the address I will pass for binding (server mode), not connecting
    /* perform a DNS lookup (address resolution) retrieve socket address information to be use for binding or 
       connecting. 
       The NULL hostname means we want to bind to all available interfaces, and 
       PORT_STR is the port number we want to use. 
       The hints structure specifies the desired socket type and address family, and servinfo will point to a 
       linked list of results that can be used for  bind() or connect() */
    int status = getaddrinfo(NULL, PORT_STR, &hints, &servinfo);
    if (status != 0) {
        syslog(LOG_ERR, "getaddrinfo: %s", gai_strerror(status));
        close(*server_fd);
        return -1;
    }

    /* Bind socket to the port */
    if (bind(*server_fd, servinfo->ai_addr, servinfo->ai_addrlen) == -1) {
        syslog(LOG_ERR, "Failed to bind socket: %s", strerror(errno));
        freeaddrinfo(servinfo);
        close(*server_fd);
        return -1;
    }
    freeaddrinfo(servinfo);

    /* Start listening for incoming connections. */
    if (listen(*server_fd, BACKLOG) == -1) {
        syslog(LOG_ERR, "Failed to listen on socket: %s", strerror(errno));
        close(*server_fd);
        return -1;
    }

    /* Set nonblocking mode: readiness can change between pselect and accept,
       so a nonblocking listener prevents accept from indefinitely delaying
       signal handling in that window */
    int flags = fcntl(*server_fd, F_GETFL);
    if (flags == -1 || fcntl(*server_fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        syslog(LOG_ERR, "Failed to set server socket nonblocking: %s", strerror(errno));
        close(*server_fd);
        return -1;
    }

    syslog(LOG_INFO, "Server listening on port %d", PORT);
    return 0;
}

/* ==========================================================================
 * setup_signal_masks - Prepare signal masks for safe signal handling.
 * Blocks SIGINT and SIGTERM in all threads and computes the mask for pselect
 * to temporarily unblock those signals during wait.
 * wait_mask: receives the mask for pselect to unblock signals during wait.
 * Returns 0 on success or -1 on failure.
 * --------------------------------------------------------------------------*/
static int setup_signal_masks(sigset_t *wait_mask) {
    sigset_t blocked_signals, previous_mask;
    
    sigemptyset(&blocked_signals);
    sigaddset(&blocked_signals, SIGINT);
    sigaddset(&blocked_signals, SIGTERM);

    int rc = pthread_sigmask(SIG_BLOCK, &blocked_signals, &previous_mask);
    if (rc != 0) {
        syslog(LOG_ERR, "Failed to block signals: %s", strerror(rc));
        return -1;
    }

    *wait_mask = previous_mask;
    sigdelset(wait_mask, SIGINT);
    sigdelset(wait_mask, SIGTERM);

    return 0;
}

/* ==========================================================================
 * create_timer_thread - Create and start the timer thread with monotonic clock.
 * Initializes condition variable attributes to use CLOCK_MONOTONIC (immune to
 * system time adjustments), creates the timer condition variable, and spawns
 * the timer thread for periodic timestamp writes.
 * timer_tid: receives the thread ID of the created timer thread.
 * Returns 0 on success or -1 on failure (resources already cleaned up).
 * --------------------------------------------------------------------------*/
static int create_timer_thread(pthread_t *timer_tid) {
    pthread_condattr_t timer_attr;
    int rc = pthread_condattr_init(&timer_attr);
    if (rc != 0) {
        syslog(LOG_ERR, "Failed to initialize timer attributes: %s", strerror(rc));
        return -1;
    }

    rc = pthread_condattr_setclock(&timer_attr, CLOCK_MONOTONIC);
    if (rc == 0) {
        rc = pthread_cond_init(&timer_cond, &timer_attr);
    }

    int attr_rc = pthread_condattr_destroy(&timer_attr);
    if (attr_rc != 0) {
        syslog(LOG_ERR, "Failed to destroy timer attributes: %s", strerror(attr_rc));
    }

    if (rc != 0) {
        syslog(LOG_ERR, "Failed to initialize timer condition: %s", strerror(rc));
        return -1;
    }

    rc = pthread_create(timer_tid, NULL, timer_thread, NULL);
    if (rc != 0) {
        syslog(LOG_ERR, "Failed to create timer thread: %s", strerror(rc));
        pthread_cond_destroy(&timer_cond);
        return -1;
    }

    return 0;
}

/* ==========================================================================
 * Opens LOCK_FILE and takes an exclusive advisory lock on it, retrying every
 * LOCK_RETRY_INTERVAL seconds until LOCK_WAIT_TIME expires, then records the
 * PID in it.
 * lock_fd: receives the lock file descriptor, which the caller must keep open
 * for the lifetime of the server.
 * Returns 0 on success or -1 on failure (descriptor already closed).
 * --------------------------------------------------------------------------
 */
static int get_single_instance_lock(int *lock_fd) {
    // Open the lock file
    *lock_fd = open(LOCK_FILE, O_CREAT | O_RDWR, 0666);
    if (*lock_fd == -1) {
        syslog(LOG_ERR, "Failed to open lock file: %s", strerror(errno));
        return -1;
    }

    /*
     * Keep an exclusive advisory lock for the lifetime of the server. If
     * another instance is still running or shutting down, retry for a bounded
     * period rather than starting a second instance immediately.
     */
    int wait_time = 0; /* Seconds spent waiting to acquire the lock. */
    while (flock(*lock_fd, LOCK_EX | LOCK_NB) == -1) {
        if (errno == EWOULDBLOCK) {
            if (wait_time >= LOCK_WAIT_TIME) {
                syslog(LOG_ERR, "Another instance of aesdsocket is still running or shutting down after %d seconds", LOCK_WAIT_TIME);
                close(*lock_fd);
                return -1;
            }
            syslog(LOG_INFO, "Another instance is running, waiting for lock... (%d/%d seconds)", wait_time, LOCK_RETRY_INTERVAL);
            sleep(LOCK_RETRY_INTERVAL);
            wait_time += LOCK_RETRY_INTERVAL;
        } else {
            syslog(LOG_ERR, "Failed to acquire lock: %s", strerror(errno));
            close(*lock_fd);
            return -1;
        }
    }

    // Write the PID to the lock file
    if (ftruncate(*lock_fd, 0) == -1 || dprintf(*lock_fd, "%d\n", getpid()) < 0) {
        syslog(LOG_ERR, "Failed to write PID to lock file: %s", strerror(errno));
        close(*lock_fd);
        return -1;
    }

    return 0;
}

/* ==========================================================================
 * Main program entry point
 * ==========================================================================
 * main - Set up the server, manage client workers, and perform shutdown.
 * argc: number of command-line arguments.
 * argv: command-line arguments; -d enables daemon mode.
 * Returns success after graceful shutdown or a nonzero status on setup or
 * runtime failure.
 * --------------------------------------------------------------------------
 */
int main(int argc, char *argv[]) {
    int daemon_mode = 0; /* Nonzero when -d requests daemon mode. */
    /* we want only one instance of aesdsocket run at a time and to accomplish this we try lock
    the LOCK_FILE declared above if we succeed we are only us running otherwiawe there is another 
    instance. If there is another istance we retry every LOCK_RETRY_INTERVAL untill we either get the lock ot
    LOCK_RETRY_INTERVAL expires */
    int lock_fd; /* Descriptor holding the single-instance advisory lock. */

    /* ensure only this istance of aesdsocket is running */
    if (get_single_instance_lock(&lock_fd) == -1) {
        return -1;
    }

    // Parse command-line arguments
    if (argc == 2 && strcmp(argv[1], "-d") == 0) {
        daemon_mode = 1;
    }

    // associate the shutdown signals to the handle_signal function to handle them
    if (setup_signal_handlers() == -1) {
        return -1;
    }


    int server_fd, client_fd; /* Listening socket and most recently accepted socket. */
    struct sockaddr_storage client_addr; /* Address returned for the accepted client. */

    openlog("aesdsocket", LOG_PID, LOG_USER);

    if (setup_server_socket(&server_fd) == -1) {
        return -1;
    }

    // Daemonize if -d argument is provided
    if (daemon_mode) {
        daemonize();
    }

    if (server_fd >= FD_SETSIZE) {
        syslog(LOG_ERR, "Server socket exceeds pselect descriptor limit");
        close(server_fd);
        close(lock_fd);
        return -1;
    }

    /*
     * Block termination signals before creating any threads so all workers
     * inherit the blocked mask. pselect temporarily unblocks those signals only
     * in the main thread, atomically with waiting for connections. The handler
     * then sets stop and interrupts the wait without doing unsafe cleanup work.
     */
    int rc; /* Result code from various system calls. */
    sigset_t wait_mask; /* Mask used by pselect to temporarily unblock termination signals during its wait. */
    if (setup_signal_masks(&wait_mask) == -1) {
        close(server_fd);
        close(lock_fd);
        return -1;
    }

    pthread_t timer_tid;
    if (create_timer_thread(&timer_tid) == -1) {
        close(server_fd);
        close(lock_fd);
        return -1;
    }


    int exit_status = EXIT_SUCCESS; /* Process status returned after cleanup. */
    while (!stop) {
        /*
         * Reap finished workers even when no new clients arrive. The one-second
         * timeout makes the loop periodically revisit the completion flags.
         */
        join_threads(0); /* joins and removes completed worker threads from the list */
        fd_set read_fds;               // Listening socket set monitored by pselect. */
        FD_ZERO(&read_fds);            // Clear all bits in the set
        FD_SET(server_fd, &read_fds);  // Add server_fd to the set
        struct timespec timeout = { .tv_sec = 1, .tv_nsec = 0 }; /* Worker-reaping interval. */
        /* check which sockets (files) are ready to be read (read_fds mask), and then wait for max timeout for 
           either a new socket to become ready or a termination signal */
        int ready = pselect(server_fd + 1, &read_fds, NULL, NULL, &timeout, &wait_mask); /* Ready count or -1. */
        if (ready == -1) {
            if (errno == EINTR) {
                continue;
            }
            syslog(LOG_ERR, "Failed to wait for connections: %s", strerror(errno));
            exit_status = EXIT_FAILURE;
            break;
        }
        if (stop || ready == 0) {
            continue;
        }

        socklen_t client_addr_len = sizeof(client_addr); /* Address buffer size and returned length. */
        /*The server is waiting to accept a connection. When a client connects, accept() creates a new socket (client_fd) 
        specifically for that client, extracts the client's address info into client_addr, and you can now use client_fd 
        to send/receive data with that client.
        The key point: server_fd keeps listening for new connections, while client_fd handles communication with this one
         client.*/
        client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_addr_len);
        if (client_fd == -1) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            syslog(LOG_ERR, "Failed to accept connection: %s", strerror(errno));
            continue;
        }

        /*
         * Each accepted connection gets its own joinable worker and list
         * entry. Once pthread_create succeeds, only that worker closes the
         * client descriptor; the main thread eventually joins and frees it.
         */
        thread_info_t *thread_info = malloc(sizeof(thread_info_t)); /* New client's list entry. */
        if (!thread_info) {
            syslog(LOG_ERR, "Failed to allocate memory for thread info");
            close(client_fd);
            continue;
        }
        thread_info->client_fd = client_fd;
        thread_info->client_addr = client_addr;
        thread_info->completed = 0;
        /* create and start the thread to handle the new connection */
        rc = pthread_create(&thread_info->thread_id, NULL, handle_client_thread, thread_info);
        if (rc != 0) {
            syslog(LOG_ERR, "Failed to create thread: %s", strerror(rc));
            close(client_fd);
            free(thread_info);
            continue;
        }
        /* insert it in the created threads list */
        SLIST_INSERT_HEAD(&thread_head, thread_info, entries);
    }/* end of main accept loop */

    /*
     * Stop accepting clients first, then request all workers to stop and wake
     * the timer. Join every thread before removing the shared data file so no
     * worker can still access it during cleanup.
     */
    syslog(LOG_INFO, "Shutting down server...");
    if (close(server_fd) == -1) {
        syslog(LOG_ERR, "Failed to close server socket: %s", strerror(errno));
    }
    stop_client_threads();
    pthread_mutex_lock(&timer_mutex);
    timer_stopping = 1; //set the flag indicating shutdown to the timer
    pthread_cond_signal(&timer_cond); // wakes up the timer handler
    pthread_mutex_unlock(&timer_mutex);
    join_threads(1); // loop in the threads list and join all the threads (client handlers)
    rc = pthread_join(timer_tid, NULL); // directly join the timer thread
    if (rc != 0) {
        syslog(LOG_ERR, "Failed to join timer thread: %s", strerror(rc));
        exit_status = EXIT_FAILURE;
    } else {
        rc = pthread_cond_destroy(&timer_cond);
        if (rc != 0) {
            syslog(LOG_ERR, "Failed to destroy timer condition: %s", strerror(rc));
            exit_status = EXIT_FAILURE;
        }
    }
    if (unlink(FILE_PATH) == -1) {
        syslog(LOG_ERR, "Failed to delete file: %s", strerror(errno));
    }
    if (close(lock_fd) == -1) {
        syslog(LOG_ERR, "Failed to close lock file: %s", strerror(errno));
    }
    if (unlink(LOCK_FILE) == -1) {
        syslog(LOG_ERR, "Failed to delete lock file: %s", strerror(errno));
    }
    syslog(LOG_INFO, "Server shutdown complete");
    closelog();
    return exit_status;
}