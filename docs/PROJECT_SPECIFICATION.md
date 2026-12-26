# SyncBox --- Distributed File Synchronization System

> A cross-platform file synchronization system built with C++20,
> designed to keep files and directories consistent across multiple
> devices through a central server.

**Document version:** 1.0\
**Status:** Proposed\
**Project type:** Systems programming + backend engineering + full-stack
dashboard\
**Initial target platform:** Linux (Windows and macOS planned
extensions)

------------------------------------------------------------------------

## 1. Project Overview

SyncBox is a client-server file synchronization system inspired by
products such as Dropbox. Users install a SyncBox client on multiple
devices and choose a local directory to synchronize. The client detects
local changes, communicates with a central server, and applies remote
changes to keep all connected devices consistent.

The project is intended to demonstrate practical software engineering
skills, including:

-   C++ systems programming and resource management.
-   Filesystem monitoring and file I/O.
-   TCP/IP networking and asynchronous programming.
-   Client-server architecture and API design.
-   Database design and persistent metadata.
-   Concurrency, reliability, and fault recovery.
-   Testing, benchmarking, documentation, and deployment.

The first release will use a centralized architecture. Peer-to-peer
synchronization, advanced delta encoding, and end-to-end encryption may
be considered as later extensions.

## 2. Problem Statement

Moving files manually between devices creates duplicated work and
inconsistent copies. A file changed on one device may remain outdated on
another. Interrupted transfers can also lead to incomplete files, while
simultaneous edits can overwrite useful work.

SyncBox aims to provide an automated synchronization service that:

1.  Monitors selected local directories.
2.  Detects file creation, modification, deletion, and rename
    operations.
3.  Transfers changed content securely to a central server.
4.  Notifies other connected devices about remote changes.
5.  Preserves file versions and detects conflicting edits.
6.  Recovers safely after network interruptions or application restarts.

## 3. Goals and Non-Goals

### 3.1 Goals for the first release

-   Synchronize a selected directory between at least two clients.
-   Support file and directory creation, modification, deletion, and
    rename.
-   Transfer large files in chunks.
-   Verify content integrity using SHA-256.
-   Persist file metadata and synchronization state.
-   Resume interrupted transfers.
-   Detect concurrent modifications and preserve both copies.
-   Provide a basic web dashboard for account, device, and activity
    visibility.
-   Run the server and database through Docker Compose.
-   Include automated tests and reproducible benchmarks.

### 3.2 Non-goals for the first release

-   Fully decentralized peer-to-peer synchronization.
-   Real-time collaborative editing of the same document.
-   Guaranteed conflict-free merging of arbitrary file formats.
-   Enterprise identity management or multi-region availability.
-   Full Dropbox-level scalability or production hardening.
-   End-to-end encryption in the initial milestone. TLS protects data in
    transit; server-side storage encryption and key management require
    separate design work.

## 4. Users and Main Use Cases

### 4.1 Primary user

A developer or individual who works across two or more computers and
wants a selected directory to remain synchronized.

### 4.2 Main use cases

1.  A user creates a file on Device A. The file appears on Device B.
2.  A user edits a file on Device B. The updated content reaches Device
    A.
3.  A user deletes a file on one device. The deletion is propagated to
    other devices.
4.  A user disconnects a device, edits files offline, and reconnects
    later. Pending changes are reconciled.
5.  Two devices modify the same file before synchronizing. SyncBox
    detects the conflict and preserves both versions.
6.  A large file transfer is interrupted. SyncBox resumes from verified
    completed chunks.
7.  A user reviews connected devices, recent activity, and file versions
    in the dashboard.

## 5. Scope and Delivery Strategy

Development is divided into milestones. Each milestone should produce a
working, testable result.

  -----------------------------------------------------------------------
  Milestone               Scope                   Exit criteria
  ----------------------- ----------------------- -----------------------
  M0 --- Foundation       Repository, build       Client and server
                          system, architecture,   skeletons compile
                          documentation           

  M1 --- Filesystem       Directory scan,         Changes are detected
                          metadata, hashing,      and tested locally
                          watcher                 

  M2 --- Networking       Client-server           A client can upload and
                          connection and file     download a file
                          transfer                

  M3 --- Persistence      Database, metadata,     Metadata survives
                          version history         server restart

  M4 --- Synchronization  Two-way sync, device    Two clients synchronize
                          state, conflict         changes
                          detection               

  M5 --- Reliability      Offline queue, retries, Interrupted operations
                          resumable transfer      recover safely

  M6 --- Dashboard        React interface and     User can inspect files
                          live activity           and devices

  M7 --- Release          Tests, Docker, CI,      Reproducible demo and
                          benchmarks,             release package
                          documentation           
  -----------------------------------------------------------------------

**Estimated schedule:** approximately 7--8 weeks for a focused first
implementation. The schedule is an estimate, not a fixed commitment;
platform-specific filesystem work and synchronization edge cases may
take longer.

------------------------------------------------------------------------

## 6. Technology Stack

  -----------------------------------------------------------------------
  Area                    Technology              Responsibility
  ----------------------- ----------------------- -----------------------
  Core language           C++20                   Client and server
                                                  implementation

  Networking              Boost.Asio              Asynchronous I/O and
                                                  networking

  HTTP/WebSocket          Boost.Beast             HTTP APIs and live
                                                  event channel

  Build                   CMake                   Build configuration

  Server metadata         PostgreSQL              Users, devices, file
                                                  metadata, versions

  Client metadata         SQLite                  Local sync state and
                                                  pending operations

  Integrity               SHA-256                 Content verification
                                                  and deduplication

  Serialization           JSON library            API payloads and
                          (e.g. nlohmann/json)    messages

  Testing                 GoogleTest              Unit and integration
                                                  tests

  Dashboard               React + TypeScript      Browser-based
                                                  management UI

  Styling                 Tailwind CSS            Dashboard styling

  Deployment              Docker + Docker Compose Local and server
                                                  deployment

  CI                      GitHub Actions          Build and test
                                                  automation

  Documentation           Markdown, Mermaid,      Project and code
                          Doxygen, OpenAPI        documentation
  -----------------------------------------------------------------------

### 6.1 Technology boundaries

-   The C++ client owns filesystem scanning, watching, hashing, local
    state, and synchronization decisions.
-   The C++ server owns authentication, authorization, metadata, file
    transfer coordination, version management, and event delivery.
-   PostgreSQL stores metadata, not the primary file contents.
-   File content is stored in a server-side storage directory in the
    initial release. The storage interface should allow a future
    object-storage implementation.
-   The React dashboard communicates with the server through documented
    HTTP APIs and WebSocket events. It does not access the filesystem
    directly.

------------------------------------------------------------------------

## 7. High-Level Architecture

``` mermaid
flowchart TD
    A[Client Device A] -->|HTTPS / WebSocket| S[SyncBox Server]
    B[Client Device B] -->|HTTPS / WebSocket| S
    C[Client Device C] -->|HTTPS / WebSocket| S
    D[React Dashboard] -->|HTTPS / WebSocket| S
    S --> DB[(PostgreSQL Metadata)]
    S --> FS[(File Blob Storage)]
    A --> LA[(Local SQLite State)]
    B --> LB[(Local SQLite State)]
    C --> LC[(Local SQLite State)]
```

### 7.1 Client components

1.  **Filesystem Scanner** --- Performs an initial and periodic
    directory scan.
2.  **Filesystem Watcher** --- Receives operating-system notifications
    about changes.
3.  **Event Debouncer** --- Coalesces duplicate or noisy filesystem
    events.
4.  **Metadata Collector** --- Reads file size, timestamps, and file
    identity where available.
5.  **Hashing Service** --- Computes SHA-256 hashes without loading
    entire files into memory.
6.  **Sync Engine** --- Compares local state with remote state and
    creates operations.
7.  **Transfer Manager** --- Uploads and downloads files or chunks.
8.  **Local State Store** --- Persists known versions, pending
    operations, and transfer state.
9.  **Network Client** --- Handles HTTP, WebSocket, TLS, retries, and
    protocol serialization.
10. **Safe File Applier** --- Writes downloaded content to temporary
    paths and atomically replaces destinations where supported.

### 7.2 Server components

1.  **HTTP API** --- Exposes authentication, file, device, and
    synchronization endpoints.
2.  **Authentication Service** --- Validates credentials and issues
    access tokens.
3.  **Authorization Layer** --- Ensures users can only access their own
    files and devices.
4.  **Metadata Service** --- Reads and updates file and device records.
5.  **Transfer Service** --- Coordinates chunk upload, verification, and
    download.
6.  **Blob Storage Service** --- Stores content by generated storage key
    or content hash.
7.  **Version Manager** --- Maintains immutable file-version records.
8.  **Sync Coordinator** --- Determines remote changes and creates
    synchronization events.
9.  **WebSocket Event Service** --- Notifies connected clients about
    changes.
10. **Background Jobs** --- Handles cleanup, integrity checks, and
    expired upload sessions.

### 7.3 Storage layout

A possible server-side layout:

``` text
storage/
  blobs/
    ab/
      abcd...       # content-addressed blob
  temporary/
    uploads/
      <upload-session-id>/
        000000.part
        000001.part
```

Do not use user-provided paths as physical storage paths. Generate
storage keys on the server and validate all logical paths.

------------------------------------------------------------------------

## 8. Repository Structure

``` text
SyncBox/
├── client/
│   ├── include/syncbox/
│   │   ├── filesystem/
│   │   ├── watcher/
│   │   ├── sync/
│   │   ├── network/
│   │   └── storage/
│   └── src/
├── server/
│   ├── include/syncbox/
│   │   ├── api/
│   │   ├── auth/
│   │   ├── storage/
│   │   ├── sync/
│   │   └── network/
│   └── src/
├── shared/
│   ├── include/syncbox/
│   │   ├── protocol/
│   │   ├── models/
│   │   └── utilities/
│   └── src/
├── dashboard/
├── migrations/
├── tests/
│   ├── unit/
│   ├── integration/
│   └── system/
├── docker/
├── scripts/
├── docs/
│   ├── 01-project-overview/
│   ├── 02-architecture/
│   ├── 03-protocol/
│   ├── 04-database/
│   ├── 05-api/
│   ├── 06-engineering/
│   ├── 07-testing/
│   ├── 08-performance/
│   ├── decisions/
│   └── development/
├── CMakeLists.txt
├── README.md
└── LICENSE
```

The exact source layout can evolve as implementation details become
clearer. Keep module boundaries explicit and avoid circular dependencies
between client, server, and shared code.

------------------------------------------------------------------------

## 9. Functional Requirements

### FR-01: Account access

-   A user can register and log in.
-   Passwords are never stored in plaintext.
-   Authenticated requests identify the user.
-   Tokens can expire and be revoked according to the authentication
    design.

### FR-02: Device management

-   A user can register multiple devices.
-   Each device has a stable device identifier.
-   The server records last-seen and connection status.
-   A user can revoke a device.

### FR-03: Folder synchronization

-   A client can configure a local root directory.
-   The client performs an initial scan.
-   The client detects changes after setup.
-   A client can pause and resume synchronization.

### FR-04: File operations

-   Create, modify, delete, and rename operations are synchronized.
-   Directory structure is preserved.
-   File contents are verified after transfer.
-   Unsupported file types or paths are handled safely and documented.

### FR-05: Transfer management

-   Large files are transferred in chunks.
-   Upload progress is persisted.
-   Interrupted transfers can resume.
-   The server validates chunk size, index, and integrity.
-   Repeated requests are safe and idempotent where applicable.

### FR-06: Version history

-   Each committed content change creates a version record.
-   Previous versions remain retrievable according to retention policy.
-   Deletions are represented by tombstones before eventual cleanup.

### FR-07: Conflict handling

-   Concurrent changes are detected.
-   The system does not silently discard either version.
-   A conflict copy or recoverable version is created.
-   The conflict outcome is visible to the user.

### FR-08: Dashboard

-   Users can view devices and their status.
-   Users can view file metadata and recent activity.
-   Users can inspect version history.
-   Users can see synchronization errors.

------------------------------------------------------------------------

## 10. Non-Functional Requirements

  -----------------------------------------------------------------------
  ID                      Requirement             Initial target or
                                                  principle
  ----------------------- ----------------------- -----------------------
  NFR-01                  Integrity               Verify transferred
                                                  content with SHA-256

  NFR-02                  Reliability             Recover pending work
                                                  after restart

  NFR-03                  Memory                  Stream large files;
                                                  avoid whole-file
                                                  buffering

  NFR-04                  Security                TLS in transit and
                                                  authorization on every
                                                  resource

  NFR-05                  Consistency             Never silently
                                                  overwrite a detected
                                                  concurrent edit

  NFR-06                  Observability           Structured logs with
                                                  request and operation
                                                  IDs

  NFR-07                  Portability             Isolate
                                                  platform-specific
                                                  filesystem code

  NFR-08                  Maintainability         Modular C++ code,
                                                  tests, and documented
                                                  interfaces

  NFR-09                  Performance             Benchmark before
                                                  claiming throughput or
                                                  latency

  NFR-10                  Recoverability          Idempotent operations
                                                  and resumable transfers
  -----------------------------------------------------------------------

Performance targets should be established after a baseline
implementation and measured on documented hardware. Do not claim
arbitrary throughput or latency figures.

------------------------------------------------------------------------

## 11. Filesystem Monitoring Design

### 11.1 Initial scan

When a user configures a folder, the client recursively scans it and
records:

-   Relative path.
-   Entry type (file or directory).
-   File size.
-   Modification time.
-   Platform file identity where available.
-   Content hash for regular files.

### 11.2 Watcher implementations

Use a platform abstraction:

``` cpp
class FileWatcher {
public:
    using EventCallback = std::function<void(const FileEvent&)>;

    virtual ~FileWatcher() = default;
    virtual void start(EventCallback callback) = 0;
    virtual void stop() = 0;
};
```

Possible platform backends:

  Platform   Native mechanism
  ---------- -----------------------
  Linux      inotify
  Windows    ReadDirectoryChangesW
  macOS      FSEvents

Start with Linux. Add other backends only after the abstraction and
event model are stable.

### 11.3 Event handling

Filesystem watchers can emit duplicate events, combine events, or
overflow their event queue. Therefore:

-   Debounce bursts of events.
-   Treat watcher notifications as hints, not a perfect source of truth.
-   Periodically rescan the directory.
-   Reconcile the scan with persisted state.
-   Ignore SyncBox's own internal temporary files.
-   Avoid following symbolic links by default.

### 11.4 Rename detection

Some operating systems provide paired rename events; others may provide
less reliable notifications. The initial implementation may infer a
rename by comparing file identity or metadata, but must fall back to
delete-plus-create when identity cannot be established.

------------------------------------------------------------------------

## 12. File Integrity and Transfer Design

### 12.1 Content hashing

Use SHA-256 to identify file content and verify transfers.

Hash files incrementally using a streaming API. Do not read a large file
entirely into RAM just to calculate its hash.

A content hash can support:

-   Integrity verification.
-   Detection of unchanged content.
-   Content-addressed storage.
-   Deduplication within an authorized scope.

### 12.2 Chunked transfers

A file is divided into fixed-size chunks. The initial chunk size can be
configurable, with a sensible default such as 4 MiB. Benchmark different
sizes before finalizing.

Each upload session tracks:

-   Upload session ID.
-   File/version ID.
-   Total file size.
-   Chunk size.
-   Expected chunk count.
-   Received chunk indexes.
-   Per-chunk checksums.
-   Final content hash.
-   Session expiry.

### 12.3 Upload flow

``` mermaid
sequenceDiagram
    participant C as Client
    participant S as Server
    participant T as Temporary Storage
    participant DB as Metadata DB
    participant B as Blob Storage

    C->>S: Create upload session
    S->>DB: Persist session metadata
    S-->>C: Session ID and chunk parameters
    loop Each missing chunk
        C->>S: Upload chunk
        S->>T: Write and verify chunk
        S-->>C: Chunk accepted
    end
    C->>S: Complete upload
    S->>T: Assemble and verify full file
    S->>B: Commit content blob
    S->>DB: Create version and update metadata
    S-->>C: Upload committed
```

### 12.4 Safe file application

For downloads:

1.  Download to a temporary file in the destination filesystem where
    possible.
2.  Verify the complete file hash.
3.  Apply safe permissions and metadata.
4.  Atomically rename the temporary file into place where supported.
5.  Update local sync state only after successful application.

If verification or replacement fails, preserve the existing destination
and report an actionable error.

------------------------------------------------------------------------

## 13. Synchronization Model

### 13.1 Core concepts

-   **File identity:** A logical file record owned by a user.
-   **File version:** An immutable record representing a particular
    content state.
-   **Device cursor:** A per-device position in the user's change
    history.
-   **Tombstone:** A durable record that a file was deleted.
-   **Sync operation:** A durable action to upload, download, delete, or
    resolve a conflict.

### 13.2 Basic synchronization workflow

``` mermaid
flowchart TD
    A[Detect local event or periodic scan] --> B[Normalize and debounce event]
    B --> C[Read current file metadata]
    C --> D[Calculate or reuse content hash]
    D --> E[Compare with local and remote state]
    E --> F{What changed?}
    F -->|Local only| G[Queue upload]
    F -->|Remote only| H[Queue download]
    F -->|Both changed| I[Create conflict]
    F -->|No content change| J[Update scan metadata]
    G --> K[Transfer and commit]
    H --> L[Download, verify, apply]
    I --> M[Preserve both versions]
    K --> N[Persist new sync cursor]
    L --> N
    M --> N
    J --> N
```

### 13.3 Remote change feed

The server should maintain an ordered change history per user or
synchronization root. Each device stores its last acknowledged cursor
and asks for changes after that cursor.

A cursor is preferable to relying solely on client timestamps, because
device clocks can be incorrect or drift.

### 13.4 Conflict detection

A conflict occurs when a device's base version is no longer the current
server version when the device attempts to commit its change.

For example:

-   Device A starts from version 4.
-   Device B starts from version 4.
-   Device A commits version 5.
-   Device B attempts to commit based on version 4.

The server detects that Device B's base version is stale. It must
preserve Device A's committed version and Device B's submitted content
as a conflict version or conflict copy.

### 13.5 Initial conflict policy

Use a preserve-both strategy. Create a conflict copy with a
deterministic, unique name and retain both version records. Do not use
modification time alone to decide which content wins.

### 13.6 Deletion handling

Represent deletions as tombstones. A tombstone is retained until all
relevant devices have advanced beyond the deletion event or a documented
retention policy allows cleanup. This prevents an offline device from
accidentally resurrecting a deleted file.

------------------------------------------------------------------------

## 14. Database Design

The initial database uses PostgreSQL for server metadata and SQLite for
client state.

### 14.1 Server tables

#### users

  Column          Type          Notes
  --------------- ------------- -----------------------------
  id              UUID          Primary key
  email           VARCHAR       Unique, normalized
  password_hash   TEXT          Argon2id or equivalent hash
  created_at      TIMESTAMPTZ   Creation time
  updated_at      TIMESTAMPTZ   Last update

#### devices

  Column         Type          Notes
  -------------- ------------- -------------------------
  id             UUID          Primary key
  user_id        UUID          Foreign key to users
  device_name    VARCHAR       User-visible name
  platform       VARCHAR       Linux, Windows, macOS
  last_seen_at   TIMESTAMPTZ   Last successful contact
  revoked_at     TIMESTAMPTZ   Nullable
  created_at     TIMESTAMPTZ   Registration time

#### sync_roots

  Column       Type          Notes
  ------------ ------------- --------------------------
  id           UUID          Primary key
  user_id      UUID          Owner
  name         VARCHAR       User-visible folder name
  created_at   TIMESTAMPTZ   Creation time

#### files

  Column               Type          Notes
  -------------------- ------------- ---------------------------
  id                   UUID          Primary key
  sync_root_id         UUID          Synchronization root
  parent_id            UUID          Nullable parent directory
  relative_path        TEXT          Normalized logical path
  entry_type           VARCHAR       file or directory
  current_version_id   UUID          Nullable current version
  is_deleted           BOOLEAN       Tombstone state
  updated_at           TIMESTAMPTZ   Last metadata update

Add a uniqueness constraint appropriate to the chosen path model, such
as `(sync_root_id, relative_path)` for active logical paths. Handle case
sensitivity consistently across supported platforms.

#### file_versions

  Column                 Type          Notes
  ---------------------- ------------- ---------------------------
  id                     UUID          Primary key
  file_id                UUID          File record
  version_number         BIGINT        Monotonic per file
  content_hash           CHAR(64)      SHA-256 hex digest
  size_bytes             BIGINT        Content size
  storage_key            TEXT          Server-generated blob key
  created_by_device_id   UUID          Originating device
  created_at             TIMESTAMPTZ   Commit time
  base_version_id        UUID          Version used as edit base

#### upload_sessions

  Column          Type          Notes
  --------------- ------------- ----------------------------------------------
  id              UUID          Primary key
  user_id         UUID          Owner
  device_id       UUID          Uploading device
  file_id         UUID          Target logical file
  expected_size   BIGINT        Expected bytes
  expected_hash   CHAR(64)      Expected full hash
  chunk_size      INTEGER       Bytes per chunk
  chunk_count     INTEGER       Expected chunks
  status          VARCHAR       open, assembling, committed, failed, expired
  expires_at      TIMESTAMPTZ   Session expiry

#### upload_chunks

  Column              Type          Notes
  ------------------- ------------- ---------------------
  upload_session_id   UUID          Session foreign key
  chunk_index         INTEGER       Zero-based index
  chunk_hash          CHAR(64)      Chunk digest
  size_bytes          INTEGER       Received size
  received_at         TIMESTAMPTZ   Receipt time

Use `(upload_session_id, chunk_index)` as a composite primary key.

#### change_events

  Column       Type          Notes
  ------------ ------------- --------------------------------
  id           BIGINT        Ordered event cursor
  user_id      UUID          Event owner
  file_id      UUID          Affected file
  version_id   UUID          Nullable version
  event_type   VARCHAR       create, update, delete, rename
  created_at   TIMESTAMPTZ   Server event time

#### device_cursors

  Column          Type          Notes
  --------------- ------------- -------------------------
  device_id       UUID          Device
  sync_root_id    UUID          Root
  last_event_id   BIGINT        Last acknowledged event
  updated_at      TIMESTAMPTZ   Last cursor update

### 14.2 Entity relationship diagram

``` mermaid
erDiagram
    USERS ||--o{ DEVICES : owns
    USERS ||--o{ SYNC_ROOTS : owns
    SYNC_ROOTS ||--o{ FILES : contains
    FILES ||--o{ FILE_VERSIONS : has
    DEVICES ||--o{ FILE_VERSIONS : creates
    USERS ||--o{ CHANGE_EVENTS : receives
    DEVICES ||--o{ DEVICE_CURSORS : tracks
    SYNC_ROOTS ||--o{ DEVICE_CURSORS : tracks
    DEVICES ||--o{ UPLOAD_SESSIONS : starts
    UPLOAD_SESSIONS ||--o{ UPLOAD_CHUNKS : contains
```

This is a logical starting model. Foreign keys, indexes, deletion
semantics, and transaction boundaries must be finalized during database
implementation.

### 14.3 Client SQLite tables

At minimum:

-   `local_files`: known local path, hash, size, modification time, last
    known remote version.
-   `pending_operations`: durable queued upload, download, delete, and
    rename operations.
-   `transfer_state`: upload/download session and completed chunks.
-   `sync_cursors`: last applied remote event per root.
-   `client_config`: local root and non-secret configuration.

Do not store plaintext passwords or long-lived secrets in the local
database.

------------------------------------------------------------------------

## 15. API Design

All endpoints are versioned under `/api/v1`. The exact schemas should be
maintained in an OpenAPI specification as implementation proceeds.

### 15.1 Authentication

  Method   Endpoint           Purpose
  -------- ------------------ ----------------------------
  POST     `/auth/register`   Create an account
  POST     `/auth/login`      Authenticate
  POST     `/auth/refresh`    Refresh access credentials
  POST     `/auth/logout`     Revoke or end a session

### 15.2 Devices

  Method   Endpoint                Purpose
  -------- ----------------------- ---------------------
  POST     `/devices`              Register a device
  GET      `/devices`              List user's devices
  DELETE   `/devices/{deviceId}`   Revoke a device

### 15.3 Files and versions

  Method   Endpoint                                 Purpose
  -------- ---------------------------------------- -----------------------------
  GET      `/files`                                 List files in a sync root
  GET      `/files/{fileId}`                        Get file metadata
  GET      `/files/{fileId}/versions`               List versions
  GET      `/files/{fileId}/versions/{versionId}`   Download a version
  DELETE   `/files/{fileId}`                        Create a deletion tombstone

### 15.4 Transfers

  Method   Endpoint                                Purpose
  -------- --------------------------------------- --------------------------
  POST     `/uploads`                              Create upload session
  PUT      `/uploads/{sessionId}/chunks/{index}`   Upload one chunk
  GET      `/uploads/{sessionId}`                  Get upload progress
  POST     `/uploads/{sessionId}/complete`         Verify and commit upload
  DELETE   `/uploads/{sessionId}`                  Cancel upload
  GET      `/downloads/{versionId}`                Download file content

### 15.5 Synchronization

  Method   Endpoint                          Purpose
  -------- --------------------------------- ---------------------------------------------
  GET      `/sync/changes?cursor={cursor}`   Get changes after cursor
  POST     `/sync/ack`                       Acknowledge applied changes
  POST     `/sync/commit`                    Commit a file change against a base version
  WS       `/events`                         Receive live change notifications

### 15.6 Example upload request

``` json
{
  "sync_root_id": "root-uuid",
  "relative_path": "src/project.cpp",
  "size_bytes": 1048576,
  "content_hash": "64-character-sha256-hex",
  "base_version_id": "previous-version-uuid"
}
```

### 15.7 Example server response

``` json
{
  "upload_session_id": "upload-uuid",
  "chunk_size": 4194304,
  "chunk_count": 1,
  "expires_at": "2026-12-28T12:00:00Z"
}
```

These payloads are illustrative. Define strict schemas, validation, size
limits, authentication requirements, and error responses in OpenAPI
before treating them as a stable contract.

### 15.8 WebSocket events

Example event:

``` json
{
  "event": "FILE_VERSION_CREATED",
  "event_id": 128,
  "file_id": "file-uuid",
  "version_id": "version-uuid",
  "created_at": "2026-12-27T10:30:00Z"
}
```

WebSocket messages are notifications, not the sole source of truth.
Clients must be able to reconnect and fetch missed events using their
persisted cursor.

------------------------------------------------------------------------

## 16. Security Design

Security is part of the architecture, not a final polish task.

### 16.1 Authentication and authorization

-   Hash passwords using Argon2id or a vetted password-hashing library.
-   Use TLS for network communication.
-   Use short-lived access tokens and a deliberate refresh/revocation
    design.
-   Authorize every file, version, device, and upload-session request
    against the authenticated user.
-   Never trust a client-supplied user ID as proof of ownership.

### 16.2 Filesystem and path safety

-   Treat all client-supplied paths as untrusted.
-   Reject absolute paths, traversal sequences, and invalid path forms.
-   Normalize paths and enforce containment within the configured sync
    root.
-   Avoid following symbolic links by default.
-   Generate server storage keys independently of user filenames.
-   Protect against symlink and time-of-check/time-of-use races when
    applying files.

### 16.3 Transfer safety

-   Enforce maximum file size, chunk size, and concurrent session
    limits.
-   Verify chunk and final file hashes.
-   Use temporary storage until the full upload is validated.
-   Expire abandoned upload sessions.
-   Apply rate limits and storage quotas.
-   Make upload completion idempotent.

### 16.4 Secrets and logging

-   Do not commit credentials, signing keys, or database passwords.
-   Use environment variables or a secrets manager for deployment
    configuration.
-   Never log passwords, access tokens, or sensitive file contents.
-   Use request IDs and operation IDs for traceability.

### 16.5 Threat model

Document and test at least these risks:

-   Unauthorized file access between users.
-   Directory traversal and path manipulation.
-   Maliciously large uploads and resource exhaustion.
-   Forged or replayed transfer operations.
-   Insecure temporary file handling.
-   Symlink attacks.
-   Token theft and credential exposure.
-   Malformed protocol messages.

------------------------------------------------------------------------

## 17. Reliability and Concurrency

### 17.1 Durable operation queue

Every operation that must survive a restart should be persisted before
it is considered queued. The client should track states such as:

`pending -> in_progress -> completed`

Failures should move to a retryable or terminal error state with a
recorded reason.

### 17.2 Retry policy

Use bounded exponential backoff with jitter for transient network
errors. Do not retry permanent failures such as invalid credentials or
rejected paths without user or configuration changes.

### 17.3 Idempotency

Each logical operation should have a stable operation ID. Replaying an
operation after a timeout must not create duplicate versions or corrupt
state.

### 17.4 Concurrency model

A practical initial design:

-   One event loop or a small number of I/O contexts for asynchronous
    network operations.
-   A bounded thread pool for hashing and blocking filesystem work.
-   A serialized state-transition mechanism per file or sync root.
-   Database connection pooling on the server.
-   Explicit synchronization around shared mutable state.

Avoid unbounded thread creation. Use RAII, smart pointers, clear
ownership, and bounded queues.

### 17.5 Shutdown behavior

On graceful shutdown:

1.  Stop accepting new work.
2.  Stop filesystem watchers.
3.  Persist pending operation and transfer state.
4.  Allow bounded in-flight work to finish or mark it resumable.
5.  Close network connections and database resources cleanly.

------------------------------------------------------------------------

## 18. Testing Strategy

### 18.1 Unit tests

Test isolated components:

-   Path normalization and validation.
-   File metadata collection.
-   Hashing correctness.
-   Event debouncing.
-   Rename inference.
-   Chunk boundary calculations.
-   Protocol serialization and validation.
-   Conflict detection.
-   Retry/backoff calculation.
-   SQLite state transitions.

### 18.2 Integration tests

Test interactions between components:

-   Client connects to server.
-   User registers and authenticates.
-   File upload and download.
-   Chunk retry and resume.
-   Metadata survives server restart.
-   WebSocket reconnect and missed-event recovery.
-   Version history retrieval.
-   Device revocation.

### 18.3 System tests

Run multiple client instances against one server:

-   Create a file on client A and verify it on client B.
-   Modify a file on B and verify it on A.
-   Delete a file and verify tombstone propagation.
-   Disconnect a client, edit offline, reconnect, and verify
    convergence.
-   Modify the same file concurrently and verify both versions are
    preserved.
-   Interrupt a large transfer and verify resume.
-   Restart the server during an upload and verify recovery.
-   Fill a disk or deny permissions and verify safe error handling.

### 18.4 Test data

Maintain deterministic test fixtures:

-   Empty file.
-   Small text file.
-   Binary file.
-   Large file.
-   Unicode filename.
-   Nested directory tree.
-   File with spaces and punctuation.
-   File with restricted permissions.
-   Concurrently modified file.

### 18.5 CI checks

Every pull request should run:

-   CMake configure and build.
-   Formatting/lint checks.
-   Unit tests.
-   Relevant integration tests.
-   Static analysis where practical.
-   Dependency and secret checks.

------------------------------------------------------------------------

## 19. Performance and Benchmarking

Benchmark only after correctness is established.

### 19.1 Metrics

-   Initial directory scan duration.
-   Time to detect a local change.
-   Time from upload start to server commit.
-   End-to-end synchronization latency.
-   Throughput for different file sizes.
-   Peak client and server memory usage.
-   CPU utilization during hashing.
-   Number of concurrent transfers handled.
-   Recovery time after network interruption.

### 19.2 Benchmark scenarios

  Scenario               Variables
  ---------------------- ------------------------------------------------
  Small files            Many files between 1 KB and 100 KB
  Medium files           Files between 1 MB and 20 MB
  Large files            Files above 100 MB
  Concurrent clients     1, 5, 10, and more as resources allow
  Network interruption   Disconnect during different transfer stages
  Duplicate content      Upload identical content under different paths
  Deep directory tree    Many nested directories and entries

Record hardware, operating system, compiler, build mode, network
conditions, dataset, and test procedure. Publish measured results with
methodology; do not invent performance claims.

------------------------------------------------------------------------

## 20. Dashboard Scope

The dashboard is a supporting interface for observing and managing the
synchronization system.

### Pages

1.  **Authentication** --- Registration and login.
2.  **Overview** --- Sync status, storage usage, and recent activity.
3.  **Files** --- File listing and metadata.
4.  **Devices** --- Registered devices and last-seen status.
5.  **Versions** --- Version history and restore actions.
6.  **Activity** --- Uploads, downloads, deletions, errors, and
    conflicts.
7.  **Settings** --- Account and synchronization preferences.

The dashboard should not become a substitute for the C++ client. Local
folder watching and synchronization remain client responsibilities.

------------------------------------------------------------------------

## 21. Deployment Plan

### 21.1 Local development

Use Docker Compose for:

-   SyncBox server.
-   PostgreSQL.
-   Optional development tools.

The C++ client can initially run directly on the host so it can access a
real test directory.

### 21.2 Example services

``` yaml
services:
  postgres:
    image: postgres:16
    environment:
      POSTGRES_DB: syncbox
      POSTGRES_USER: syncbox
      POSTGRES_PASSWORD: ${POSTGRES_PASSWORD}
    volumes:
      - postgres_data:/var/lib/postgresql/data

  server:
    build:
      context: .
      dockerfile: docker/server.Dockerfile
    depends_on:
      - postgres
    environment:
      DATABASE_URL: ${DATABASE_URL}
      STORAGE_ROOT: /var/lib/syncbox
    volumes:
      - syncbox_data:/var/lib/syncbox

volumes:
  postgres_data:
  syncbox_data:
```

This is a development starting point, not a production-ready deployment.
Production configuration must use managed secrets, health checks,
database readiness checks, TLS termination, backups, resource limits,
and a non-privileged runtime user.

### 21.3 Release checklist

-   Clean build from documented instructions.
-   Database migrations run successfully.
-   Server starts with documented configuration.
-   Client can register and connect.
-   Two clients can synchronize a test directory.
-   Security checks pass.
-   Tests pass.
-   Docker Compose demo works.
-   Known limitations are documented.
-   Release notes are published.

------------------------------------------------------------------------

## 22. Documentation Standards

Documentation is maintained alongside implementation. A feature is not
considered complete until its behavior, interfaces, tests, and
limitations are documented.

### 22.1 Documentation tree

``` text
docs/
├── 01-project-overview/
│   ├── problem-statement.md
│   ├── project-scope.md
│   ├── requirements.md
│   └── glossary.md
├── 02-architecture/
│   ├── system-architecture.md
│   ├── client-architecture.md
│   ├── server-architecture.md
│   ├── data-flow.md
│   └── component-interactions.md
├── 03-protocol/
│   ├── communication-protocol.md
│   ├── message-formats.md
│   ├── file-transfer-protocol.md
│   └── error-codes.md
├── 04-database/
│   ├── schema.md
│   ├── er-diagram.md
│   ├── migrations.md
│   └── versioning.md
├── 05-api/
│   ├── authentication.md
│   ├── file-operations.md
│   ├── synchronization.md
│   └── websocket-events.md
├── 06-engineering/
│   ├── synchronization-algorithm.md
│   ├── conflict-resolution.md
│   ├── concurrency-model.md
│   ├── error-handling.md
│   └── security.md
├── 07-testing/
│   ├── testing-strategy.md
│   ├── test-cases.md
│   └── test-results.md
├── 08-performance/
│   ├── benchmark-methodology.md
│   └── benchmark-results.md
├── decisions/
│   ├── ADR-001-language-and-framework.md
│   ├── ADR-002-network-protocol.md
│   ├── ADR-003-database-selection.md
│   └── ADR-004-conflict-resolution.md
└── development/
    ├── setup.md
    ├── build.md
    ├── contributing.md
    └── troubleshooting.md
```

### 22.2 Documentation workflow

For each significant feature:

1.  Describe the problem and expected behavior.
2.  Record requirements and edge cases.
3.  Update architecture, protocol, or schema documents as needed.
4.  Record important alternatives and decisions in an ADR.
5.  Implement the feature and tests.
6.  Update documentation to match actual behavior.
7.  Record known limitations and test evidence.

### 22.3 Architecture Decision Records

Use this template:

``` markdown
# ADR-NNN: Decision title

## Status
Proposed | Accepted | Superseded

## Context
What problem or constraint requires a decision?

## Decision
What approach are we choosing?

## Alternatives considered
- Alternative A
- Alternative B

## Consequences
What improves? What becomes more complex?
What trade-offs or risks are introduced?

## References
Relevant design documents, issues, or implementation links.
```

### 22.4 C++ code documentation

-   Use clear names and small interfaces.
-   Document public APIs and non-obvious invariants.
-   Use Doxygen-compatible comments for public headers.
-   Explain ownership, lifetime, thread-safety, and error behavior where
    relevant.
-   Prefer comments that explain why, not comments that merely repeat
    what code does.

------------------------------------------------------------------------

## 23. Git and Contribution Workflow

Use short-lived feature branches and pull requests.

Suggested branch names:

-   `feature/filesystem-scanner`
-   `feature/linux-watcher`
-   `feature/chunked-upload`
-   `feature/file-versioning`
-   `feature/sync-engine`
-   `fix/resume-upload-state`
-   `docs/system-architecture`

Suggested commit format:

``` text
feat(client): add recursive directory scanner
feat(server): add resumable upload sessions
fix(sync): preserve conflicting file versions
test(protocol): validate malformed upload messages
docs(architecture): document client-server data flow
```

A pull request should include:

-   Problem being solved.
-   Implementation summary.
-   Design decisions.
-   Tests added and results.
-   Documentation changes.
-   Known limitations.
-   Screenshots or logs when useful.

------------------------------------------------------------------------

## 24. Risks and Mitigations

  -----------------------------------------------------------------------
  Risk                                Mitigation
  ----------------------------------- -----------------------------------
  Watcher events are missed           Periodic full or incremental
                                      rescans

  Duplicate filesystem events         Debouncing and idempotent
                                      operations

  Device clocks disagree              Server event cursors and version
                                      checks

  Simultaneous edits                  Base-version conflict detection

  Interrupted upload                  Persisted chunk state and resumable
                                      sessions

  Corrupt transfer                    Chunk and final-file hash
                                      verification

  Server crash                        Durable metadata, temporary upload
                                      state, recovery jobs

  Path traversal                      Strict path normalization and
                                      containment checks

  Excessive memory usage              Streaming I/O and bounded queues

  Too much initial scope              Milestone-based delivery and
                                      explicit non-goals
  -----------------------------------------------------------------------

------------------------------------------------------------------------

## 25. Definition of Done

A feature is considered complete when:

-   Its expected behavior is defined.
-   Its implementation follows the module boundaries.
-   Error cases are handled.
-   Unit or integration tests cover important behavior.
-   Logs are useful without exposing secrets.
-   Relevant documentation is updated.
-   No known data-loss path remains unaddressed for the feature.
-   The change builds cleanly and passes CI.

The first public demo is ready when two independent clients can
synchronize a directory through the server, survive a temporary network
disconnection, and preserve concurrent edits as recoverable conflicts.

------------------------------------------------------------------------

## 26. Future Enhancements

After the first release is stable, consider:

1.  Windows and macOS filesystem watcher backends.
2.  Delta synchronization using block-level differences.
3.  Compression for suitable file types.
4.  Peer-to-peer transfer for devices on the same network.
5.  End-to-end encryption with a documented key-management model.
6.  Shared folders and multi-user permissions.
7.  Selective synchronization.
8.  Bandwidth limits and scheduled synchronization.
9.  File locking or advisory collaboration controls.
10. Object-storage backend.
11. Server-side garbage collection and retention policies.
12. Cross-device restore and recovery workflows.

These are extensions, not requirements for the initial milestone.

------------------------------------------------------------------------

## 27. Interview and Portfolio Talking Points

When the project is implemented and measured, it can demonstrate:

-   How a filesystem watcher works and why periodic reconciliation is
    necessary.
-   How asynchronous networking differs from blocking I/O.
-   How chunked transfers and resumability are implemented.
-   How SHA-256 supports integrity verification.
-   How version numbers and change cursors help coordinate devices.
-   How concurrent edits are detected without relying on timestamps
    alone.
-   How a durable operation queue supports offline recovery.
-   How C++ resource ownership and concurrency are managed.
-   How tests and benchmarks validate engineering claims.
-   How architecture decisions and trade-offs are documented.

Use actual implementation details and measured results when discussing
the project. Do not claim support for features that have not been
implemented.

------------------------------------------------------------------------

## 28. Immediate Next Steps

The first development tasks should be:

-   [ ] Create the GitHub repository.
-   [ ] Add this project specification as
    `docs/PROJECT_SPECIFICATION.md`.
-   [ ] Create the initial `README.md`.
-   [ ] Set up the repository structure.
-   [ ] Install and configure the C++20 toolchain and CMake.
-   [ ] Create minimal client, server, and shared library targets.
-   [ ] Add GoogleTest and a passing smoke test.
-   [ ] Write ADR-001 for the language and framework choices.
-   [ ] Implement a first directory scanner.
-   [ ] Add tests for path handling and metadata collection.

**Recommended first coding milestone:** Build a command-line C++ program
that accepts a directory path, recursively lists its files, collects
metadata, calculates SHA-256 hashes, and emits a machine-readable scan
result. This creates a small, verifiable foundation for the
synchronization engine.

------------------------------------------------------------------------

## 29. Glossary

  -----------------------------------------------------------------------
  Term                                Meaning
  ----------------------------------- -----------------------------------
  Client                              SyncBox process running on a user's
                                      device

  Server                              Central service coordinating users,
                                      metadata, and transfers

  Sync root                           Local directory selected for
                                      synchronization

  Blob                                Stored file content

  Content hash                        Digest identifying file contents

  Chunk                               A portion of a file transferred
                                      independently

  Upload session                      Server-side state for a multi-chunk
                                      upload

  File version                        Immutable record of a file's
                                      content at a point in its history

  Tombstone                           Record indicating a logical file
                                      deletion

  Cursor                              Position in an ordered stream of
                                      server changes

  Conflict                            Concurrent change based on an
                                      outdated version

  Idempotency                         Property that repeating an
                                      operation does not duplicate its
                                      effect

  Reconciliation                      Comparing observed filesystem state
                                      with known synchronization state
  -----------------------------------------------------------------------

------------------------------------------------------------------------

**End of SyncBox Project Specification --- Version 1.0**
