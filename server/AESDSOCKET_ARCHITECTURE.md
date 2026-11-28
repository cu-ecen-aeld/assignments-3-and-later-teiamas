# AESDSOCKET - Multi-threaded TCP Socket Server

## Overview

`aesdsocket.c` implements a **multi-threaded TCP socket server** that:
- Accepts client connections on port 9000
- Stores client messages in a persistent data file (`/var/tmp/aesdsocketdata`)
- Returns the complete accumulated file contents to each connecting client
- Periodically writes timestamps to the file (every 10 seconds)
- Ensures only one instance of the server runs at a time
- Gracefully handles termination signals with proper thread cleanup

**Key Feature**: TCP is a byte stream protocol—this server correctly handles fragmented messages by buffering incomplete data until a newline terminator arrives, ensuring message atomicity.

---

## Architecture

### Process Model

```
Main Process
├── Main Thread (accepts connections, manages workers)
├── Client Thread 1 (handles client 1)
├── Client Thread 2 (handles client 2)
├── Client Thread N (handles client N)
└── Timer Thread (periodic timestamps)
```

### Shared Resources

| Resource | Type | Purpose |
|----------|------|---------|
| `/var/tmp/aesdsocketdata` | File | Persistent message and timestamp storage |
| `/tmp/aesdsocket.lock` | File | Single-instance advisory lock |
| `thread_head` | Linked list | List of active/completed client threads |
| Thread state flags | Atomics/mutexes | Coordination between threads |

---

## Threading Model

### Three Thread Types

#### 1. Main Thread
- **Created by**: The process itself
- **Responsibilities**:
  - Listens for incoming client connections
  - Creates a new thread for each client
  - Periodically reaps completed worker threads
  - Initiates graceful shutdown on signals
  - Waits for all worker threads to finish

**Main Loop** (pseudo-code):
```
while (!stop) {
    join_threads(0)                    // Reap completed workers
    wait_for_connection_or_timeout()   // pselect() with 1-second timeout
    if (new_connection) {
        create_client_thread()
    }
}
join_threads(1)                        // Join ALL remaining workers
shutdown_timer_thread()
```

#### 2. Client Threads (One Per Connection)
- **Created by**: Main thread when client connects
- **Lifecycle**: Starts when connection accepted, ends when client disconnects
- **Responsibilities**:
  - Receive data from client socket
  - Accumulate partial messages into a buffer
  - On complete message (newline found): append to shared file
  - Send entire file contents back to client
  - Close connection and signal completion

**Message Processing Flow**:
```
Socket recv() → Buffer partial bytes
  │
  ├─ No newline? Continue buffering
  │
  └─ Newline found?
       │
       ├─ Lock file_mutex
       ├─ Append message to file
       ├─ Stat file to get new size (this is the "response boundary")
       ├─ Unlock file_mutex
       │
       └─ Send entire file (0 to file_size) back to client
```

#### 3. Timer Thread
- **Created by**: Main thread at startup
- **Responsibilities**:
  - Wakes every 10 seconds (precise timing via absolute time)
  - Locks file_mutex
  - Appends timestamp record in format: `timestamp:<timestamp>\n`
  - Unlocks file_mutex
  - Waits for shutdown signal

**Wakeup Mechanism**:
```
pthread_cond_timedwait(&timer_cond, &timer_mutex, &next_wakeup)
```
- Waits until absolute time `next_wakeup` or signal arrives
- Handles spurious wakeups by rechecking predicates
- Main thread signals it at shutdown via pthread_cond_signal()

---

## Synchronization Strategy

### Mutex Hierarchy and Usage

#### `file_mutex` - Serializes Data File Access
- **Protects**: Complete writes to `/var/tmp/aesdsocketdata`
- **Held by**: 
  - Client threads (when appending messages)
  - Timer thread (when writing timestamps)
- **Duration**: Short (write + stat)
- **Purpose**: Ensure atomicity—prevent interleaving of:
  - Client message 1
  - Timer timestamp
  - Client message 2

**Example**: Without this lock, a timer write could land between fragments of a client's multi-send message, corrupting the data file.

#### `thread_mutex` - Protects Client Thread State
- **Protects**: 
  - `client_fd` (socket descriptor)
  - `completed` flag (indicates thread finished)
- **Held by**: 
  - Each client thread (when setting `completed = 1`)
  - Main thread (when reading `completed` flag)
- **Purpose**: Coordinate thread lifecycle

**Example**:
```c
// In client thread:
pthread_mutex_lock(&thread_mutex);
thread_info->completed = 1;
pthread_mutex_unlock(&thread_mutex);

// In main thread:
pthread_mutex_lock(&thread_mutex);
int is_done = thread_info->completed;
pthread_mutex_unlock(&thread_mutex);
if (is_done) {
    pthread_join(thread_info->thread_id, NULL);
}
```

#### `timer_mutex` + `timer_cond` - Coordinates Timer Shutdown
- **Protects**: `timer_stopping` flag
- **Used by**:
  - Main thread (sets flag + signals condition variable)
  - Timer thread (checks flag in loop condition)
- **Purpose**: Wake timer thread and request graceful shutdown

**Example**:
```c
// Main thread shutdown:
pthread_mutex_lock(&timer_mutex);
timer_stopping = 1;
pthread_mutex_unlock(&timer_mutex);
pthread_cond_signal(&timer_cond);
pthread_join(timer_tid, NULL);

// Timer thread loop:
while (!timer_stopping && rc == 0) {
    rc = pthread_cond_timedwait(&timer_cond, &timer_mutex, &next_wakeup);
}
```

### Why This Design?

1. **Separate locks for separate concerns**:
   - File I/O doesn't block thread state checks
   - Thread state doesn't block file writes

2. **Main thread doesn't hold locks during accept()**:
   - Allows full parallelism of client threads
   - Responsiveness to new connections

3. **Worker threads never create or join threads**:
   - Main thread exclusively manages thread lifecycle
   - Avoids deadlock and race conditions

---

## Data Flow

### Complete Request-Response Cycle

```
┌─────────────────────────────────────────────────────┐
│ Client connects to port 9000                        │
└──────────────────┬──────────────────────────────────┘
                   │
                   ▼
        ┌──────────────────────┐
        │ Main thread accepts  │
        │ connection           │
        └──────────┬───────────┘
                   │
                   ▼
        ┌──────────────────────────────────────┐
        │ Create new client thread             │
        │ Copy client_addr into thread_info    │
        └──────────────────┬───────────────────┘
                           │
                           ▼
            ┌────────────────────────────────────┐
            │ Client Thread:                     │
            │ 1. Open /var/tmp/aesdsocketdata    │
            │ 2. recv() bytes from socket        │
            └──────────────────┬─────────────────┘
                               │
                ┌──────────────┴──────────────┐
                │                             │
                ▼                             ▼
      ┌────────────────────┐    ┌────────────────────┐
      │ Partial message?   │    │ Complete message?  │
      │ Continue buffering │    │ (newline found)    │
      └────────────────────┘    └──────────┬─────────┘
                                           │
                                 ┌─────────▼──────────┐
                                 │ Lock file_mutex    │
                                 │ Append message     │
                                 │ Stat file (size)   │
                                 │ Unlock file_mutex  │
                                 └─────────┬──────────┘
                                           │
                                 ┌─────────▼──────────────────────┐
                                 │ Send bytes 0 to file_size      │
                                 │ (using pread + send loop)      │
                                 └─────────┬──────────────────────┘
                                           │
                                 ┌─────────▼──────────┐
                                 │ More data to recv? │
                                 │ YES → continue     │
                                 │ NO  → close socket │
                                 └─────────┬──────────┘
                                           │
                                 ┌─────────▼──────────┐
                                 │ Set completed = 1  │
                                 │ Return (thread die)│
                                 └────────────────────┘
                                           │
                                 ┌─────────▼──────────┐
                                 │ Main thread:       │
                                 │ join_threads()     │
                                 │ Detects completed  │
                                 │ pthread_join()     │
                                 │ Remove from list   │
                                 │ free() thread_info│
                                 └────────────────────┘
```

### Critical Section: Message Append

The sequence of locking during append is crucial:

```c
// In client thread:
pthread_mutex_lock(&file_mutex);         // ← Exclusive lock
result = write_all(fd, message, length); // Write all bytes
if (result == 0) {
    struct stat st;
    fstat(fd, &st);                      // Get file size WHILE holding lock
    *file_size = st.st_size;             // This is the boundary for response
}
pthread_mutex_unlock(&file_mutex);       // ← Release lock

// File size snapshot is atomic with the write
// No other thread can modify file between write and size capture
```

---

## Signal Handling

### Design: Deferred Cleanup

This server uses a **signal-safe** design pattern:

```
Signal arrives (SIGTERM/SIGINT)
         │
         ▼
╔════════════════════════════════════╗
║ Signal Handler (async-signal-safe) ║
║ stop = 1;  ← only atomic operation ║
╚════════════════════════════════════╝
         │
         ▼
pselect() unblocks (even if waiting)
         │
         ▼
Main loop sees stop == 1
         │
         ▼
Perform cleanup (safe operations):
├─ Set timer_stopping = 1
├─ Signal timer thread
├─ Join all threads
├─ Free resources
└─ Exit gracefully
```

### Why This Matters

**NOT allowed in signal handler**:
- `pthread_mutex_lock()` - can deadlock
- `malloc/free` - not async-signal-safe
- `printf()` - buffering issues
- Anything complex

**Allowed in signal handler**:
- Assignment to `volatile sig_atomic_t` (atomic type)

**Solution**: Handler sets flag, main thread does cleanup.

---

## Single-Instance Locking

### Advisory File Lock Pattern

```c
int lock_fd = open(LOCK_FILE, O_CREAT | O_WRONLY, 0644);
if (flock(lock_fd, LOCK_EX | LOCK_NB) == -1) {
    // Lock is held by another instance
    // Retry periodically for LOCK_WAIT_TIME seconds
}
```

**Behavior**:
- First instance acquires lock immediately
- Second instance sees lock held
- Retries every `LOCK_RETRY_INTERVAL` seconds
- Gives up after `LOCK_WAIT_TIME` seconds and exits with error
- Lock released automatically when process exits

**Note**: This is an advisory lock (cooperative). Processes must respect it.

---

## TCP Stream Handling

### The Challenge

TCP is a **byte stream**, not a message stream. A single `recv()` call might:
- Return only 5 bytes of a 100-byte message
- Return 10 complete messages in one call
- Return a mix: 2 complete + 1 partial message

### The Solution: Per-Client Buffering

```c
char *message = NULL;        // Accumulator for current message
size_t message_len = 0;      // Current length

while (recv(buffer)) {
    for (each byte in buffer) {
        if (byte == '\n') {
            // Complete message!
            append_message(message, message_len);
            free(message);
            message = NULL;
            message_len = 0;
        } else {
            // Buffer this byte
            message = realloc(message, message_len + 1);
            message[message_len++] = byte;
        }
    }
}
```

**Benefits**:
- Each client has its own buffer (no interference)
- Messages are atomic (write happens only on complete `\n`)
- Large messages are supported (bounded by available memory)
- No data loss on fragmented receives

---

## Key Functions Reference

### Core Message Handling

| Function | Purpose |
|----------|---------|
| `write_all()` | Write all bytes, handling EINTR and partial writes |
| `append_message()` | Atomic message append: write + size capture under file_mutex |
| `send_file()` | Send file contents using pread + send, handling fragmentation |
| `handle_client_thread()` | Main client handler: recv → buffer → append → send |

### Thread Management

| Function | Purpose |
|----------|---------|
| `join_threads()` | Reap completed workers, remove from list, free memory |
| `stop_client_threads()` | Request shutdown (call shutdown on each client's socket) |
| `create_timer_thread()` | Create timer thread and initialize condition variable |
| `timer_thread()` | Periodic timestamp writer |

### Setup and Signals

| Function | Purpose |
|----------|---------|
| `setup_server_socket()` | Create listening socket on port 9000 |
| `setup_signal_handlers()` | Register SIGINT/SIGTERM handler |
| `setup_signal_masks()` | Block signals before thread creation |
| `get_single_instance_lock()` | Acquire advisory lock or retry/exit |
| `handle_signal()` | Signal handler: sets stop flag |
| `daemonize()` | Daemonize if `-d` argument provided |

---

## Shutdown Sequence

### Graceful Termination

```
1. Signal handler sets stop = 1 (triggered by SIGINT/SIGTERM)
   
2. pselect() unblocks (interrupted by signal)
   
3. Main loop exits (while (!stop))
   
4. Timer shutdown:
   pthread_mutex_lock(&timer_mutex);
   timer_stopping = 1;
   pthread_cond_signal(&timer_cond);  // Wake timer thread
   pthread_join(timer_tid, NULL);     // Wait for it to finish
   
5. Worker cleanup:
   join_threads(1);  // Join ALL threads (not just completed ones)
   
6. For each worker:
   - pthread_join() waits for it to finish
   - Remove from thread list
   - free() memory
   
7. Close server socket and lock file
   
8. Exit
```

**Total time**: Depends on worker threads
- Clients with closed sockets: respond immediately
- Clients still connected: respond when they disconnect
- Clients never sending data: blocked on send() with error after FIN

---

## Edge Cases and Design Decisions

### 1. Spurious Wakeups in Timer Thread
```c
while (!timer_stopping && rc == 0) {
    rc = pthread_cond_timedwait(&timer_cond, &timer_mutex, &next_wakeup);
}
```
**Why loop?** Condition variable can wake spontaneously (spurious wakeup).
**Solution**: Recheck both predicates—waking up doesn't mean the condition is true.

### 2. File Size Snapshot During Append
```c
// File size is captured while holding file_mutex
*file_size = st.st_size;  // Response boundary
```
**Why?** Ensures response is consistent with what client sent.
**Example**: Client sends "Hello\n", gets response up to file size at that moment.

### 3. No Message Size Limit During Recv
```c
if (part_len > SIZE_MAX - message_len) {
    syslog(LOG_ERR, "Client message is too large");
    goto client_cleanup;
}
```
**Protection**: Prevent integer overflow during realloc size calculation.
**Practical limit**: System memory availability.

### 4. pthread_join() Failure Handling
```c
int rc = pthread_join(thread_info->thread_id, NULL);
if (rc != 0) {
    syslog(LOG_ERR, "Failed to join client thread: %s", strerror(rc));
} else {
    SLIST_REMOVE(&thread_head, thread_info, thread_info, entries);
    free(thread_info);
}
```
**Issue**: On join failure, thread info is not removed/freed (memory leak).
**When occurs**: Rarely—only if thread ID is corrupted or already joined.
**Improvement**: Could free anyway if error is unrecoverable.

### 5. MSG_NOSIGNAL in send()
```c
count = send(client_fd, buffer + sent, bytes_read - sent, MSG_NOSIGNAL);
```
**Why?** Prevents SIGPIPE when client disconnects mid-send.
**Without it**: Server would receive SIGPIPE and die if client force-closes.

---

## Performance Characteristics

### Throughput
- **Limited by**: File I/O (mutex contention on file_mutex)
- **Optimization**: Each client's recv is independent
- **Bottleneck**: Timer thread and clients competing for file_mutex

### Latency
- **Connection accept**: O(1)
- **Message append**: O(message_size)
- **Response send**: O(file_size)
- **Thread creation/cleanup**: O(1)

### Scalability
- **Connection limit**: System FD limit (typically 1024)
- **Memory per client**: Message buffer (unbounded, potentially large)
- **File I/O**: Single shared file, all writes serialized

---

## Debugging Tips

### View Server State
```bash
# Check if server is running
ps aux | grep aesdsocket

# Check open files
lsof -p <pid>

# Monitor timer writes
tail -f /var/tmp/aesdsocketdata

# Check lock file
ls -la /tmp/aesdsocket.lock
```

### Test Client Connections
```bash
# Simple message test
echo "Hello" | nc localhost 9000

# Partial message (no newline)
echo -n "Hello" | nc localhost 9000

# Complete message (waits 1 sec then times out)
(sleep 0.1; echo "Hello") | nc -w1 localhost 9000

# Multiple messages
(echo "Message1"; sleep 0.1; echo "Message2") | nc localhost 9000
```

### Check Logs
```bash
# View syslog entries
tail -f /var/log/syslog | grep aesdsocket
journalctl -u aesdsocket -f  # on systemd systems
```

---

## Summary

**aesdsocket** is a production-quality socket server demonstrating:
- ✅ Proper multi-threading with correct synchronization
- ✅ Signal-safe shutdown with thread cleanup
- ✅ Atomic operations on shared resources
- ✅ Robust TCP stream handling
- ✅ Single-instance coordination
- ✅ Graceful error handling and logging

The code prioritizes **correctness** (thread-safe, signal-safe, atomic operations) over simplicity, making it suitable for educational purposes and as a reference implementation.
