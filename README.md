# HyperDB

HyperDB is an educational key-value database written in C++17. Phase 3 uses a
simplified LSM storage engine: durable writes go to a checksummed,
sequence-numbered WAL, then into a sorted MemTable, and background flushes
publish immutable SSTables.

## Architecture

```text
Client
  |
  v
Server (listener and lifecycle)
  |
  v
ClientHandler (one thread per connection)
  |
  +--> ProtocolParser
  |
  v
DurableStore (global mutation ordering)
  |
  +-- PUT/DELETE --> WALManager --> write() --> fsync()
  |                                      |
  |                                      v
  +-------------------------------> Storage
                                    |
                                    +--> active MemTable
                                    +--> immutable MemTables
                                    +--> SSTables + manifest
  |
  +-- GET ------------------------> Storage
```

The components have separate responsibilities:

- `Server` owns the listening socket, active connections, and handler threads.
- `ClientHandler` owns one client request-response loop.
- `ProtocolParser` validates the text protocol and creates typed requests.
- `DurableStore` orders every mutation as WAL, sync, then memory.
- `WALManager` owns WAL serialization, file locking, persistence, and recovery.
- `Storage` owns the LSM state: active MemTable, immutable MemTables, SSTable
  registry, sparse indexes, and manifest.
- `Logger` provides synchronized timestamped logging.

## Durability contract

A successful mutation follows this order:

```text
serialize record
    -> append complete record
    -> fsync WAL
    -> update active MemTable
    -> return OK
```

If HyperDB returns `OK`, the WAL record completed `fsync()` first. A crash after
that point can rebuild the mutation by replaying the WAL. Background SSTable
flushes bound live memory use; the WAL remains the recovery source for
mutations not known to be safely represented in the manifest.

All mutations pass through one mutex in `DurableStore`. This guarantees that
WAL order and in-memory update order are identical when multiple client threads
write concurrently.

## WAL format

`wal.log` is a newline-delimited text file. Records use this format:

```text
HDB1<TAB>sequence<TAB>operation<TAB>key<TAB>value<TAB>crc32
```

Example records:

```text
HDB1	1	PUT	user1	Rahul	<checksum>
HDB1	2	DELETE	user1	-	<checksum>
```

The actual checksum is an eight-character hexadecimal CRC32. Tabs, newlines,
percent signs, and control bytes in keys or values are percent-encoded.

Each record contains:

- format magic and version,
- monotonically increasing sequence number,
- `PUT` or `DELETE`,
- encoded key and value,
- checksum over every preceding field.

The WAL is protected by an advisory exclusive file lock. A second HyperDB
process cannot safely open the same WAL.

## Recovery

Recovery runs before the server starts accepting clients:

1. Create the storage directory and load `manifest.dat`.
2. Open each manifest-listed SSTable and build its sparse in-memory index.
3. Remove orphaned `sst_*.dat` files that are not in the manifest.
4. Open and exclusively lock the WAL.
5. Read records from the beginning.
6. Enforce the 64 KiB record limit.
7. Validate format, checksum, and sequence continuity.
8. Replay valid PUT and DELETE records into the MemTable.
9. Select the next WAL sequence number.

An incomplete or corrupt final record is treated as a crash-torn tail. HyperDB
logs the problem and truncates the file to the last valid record boundary.

Corruption in the middle of the WAL stops startup with a controlled error.
Skipping a middle record could produce silently incorrect database state.

## LSM storage

The MemTable is a `std::map<std::string, ValueEntry>`, so flushes are already in
sorted key order. Each value entry stores:

```cpp
struct ValueEntry {
    std::uint64_t sequenceNumber;
    std::string value;
    bool tombstone;
};
```

Deletes write tombstones instead of erasing keys immediately. Tombstones are
flushed to SSTables and hide older values until a future compaction phase can
drop obsolete records.

The default MemTable thresholds are:

- 100,000 entries
- 8 MiB estimated key/value entry bytes

When either threshold is reached, `Storage` freezes the active MemTable, creates
a new active MemTable for incoming writes, and queues the frozen table for the
background flush thread. Reads check the active MemTable, immutable MemTables,
and SSTables. If multiple versions exist, the highest sequence number wins.

SSTables are immutable binary files named `sst_000001.dat`,
`sst_000002.dat`, and so on. Each record is:

```text
uint64 sequence
uint8  tombstone
uint32 key_size
uint32 value_size
key bytes
value bytes
```

Each SSTable keeps metadata in memory: min key, max key, entry count, creation
time, and file size. A sparse index stores every 128th key with its file offset,
allowing reads to seek near the target key and scan forward.

`manifest.dat` stores live SSTable filenames newest-first. Manifest updates are
written to a temporary file, fsynced, renamed into place, and followed by a
directory fsync. A crash after SSTable creation but before manifest publication
can leave an orphaned SSTable; startup removes those orphan files.

## Build and test

Requirements:

- CMake 3.16 or newer
- C++17 compiler
- POSIX sockets and file APIs
- Linux or macOS

```bash
cmake -S . -B build -DBUILD_TESTING=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

The tests cover:

- protocol validation,
- WAL escaping and checksum detection,
- durable restart recovery,
- incomplete-tail repair,
- middle-corruption refusal,
- concurrent durable writes and replay,
- tombstone visibility,
- sorted SSTable output,
- sparse-index SSTable lookup,
- manifest reload,
- sequence-number conflict resolution across SSTables.

## Run

The default port is `5050`, avoiding the macOS AirPlay service that often uses
port `5000`. The default WAL path is `wal.log`.

Start the server:

```bash
./build/hyperdb_server
```

Specify a port and WAL path:

```bash
./build/hyperdb_server 6000 data/hyperdb.wal
```

The parent directory must already exist. SSTables are stored in a directory
derived from the WAL path; for `data/hyperdb.wal`, the SSTable directory is
`data/hyperdb.wal.sstables`.

Start a client:

```bash
./build/hyperdb_client
```

Or specify the server:

```bash
./build/hyperdb_client 127.0.0.1 6000
```

## Protocol

Every request and response ends with `\n`.

```text
PUT <key> <value>
GET <key>
DELETE <key>
```

Examples:

```text
hyperdb> PUT user1 Rahul
OK
hyperdb> GET user1
Rahul
hyperdb> DELETE user1
OK
hyperdb> GET user1
NOT_FOUND
```

Values may contain spaces. Keys cannot contain whitespace. Commands are
case-insensitive.

Responses are:

```text
OK
<stored value>
NOT_FOUND
ERROR <reason>
```

## Failure behavior

- WAL write or `fsync()` failure prevents the memory update.
- After a WAL persistence failure, mutations are rejected and reads continue.
- A memory-application failure after `fsync()` triggers controlled shutdown.
- `Ctrl-C` stops accepting clients, wakes blocked handlers, joins all threads,
  and closes the WAL.
- An acknowledged write may still have an ambiguous client outcome if the
  process crashes after `fsync()` but before the response arrives. PUT and
  DELETE are idempotent and can be retried.

## Project layout

```text
src/
├── main.cpp
├── logger.h / logger.cpp
├── protocol.h / protocol.cpp
├── storage.h / storage.cpp
├── wal_record.h / wal_record.cpp
├── wal_manager.h / wal_manager.cpp
├── durable_store.h / durable_store.cpp
├── client_handler.h / client_handler.cpp
└── server.h / server.cpp

client/
└── client.cpp

tests/
└── hyperdb_tests.cpp
```

## Current limitations

- `fsync()` runs for every mutation, limiting throughput.
- The WAL grows indefinitely.
- Recovery time grows with WAL size.
- There is no WAL checkpointing or SSTable compaction yet.
- One global mutation mutex serializes writes.
- One thread is allocated per connected client.
- CRC32 detects corruption but cannot repair it.
- Durability covers one local machine; there is no replication.

The next storage-engine step is compaction plus checkpointed or segmented WAL
retirement. Group commit can then batch concurrent writes behind one `fsync()`
without weakening the acknowledgement guarantee.
