# ADR-014: File content streams from disk, in both directions

## Status

Accepted.

## Context

Until M5 every response this server produced was a small JSON document, and
`Response` modelled that: a `std::string body` the transport copies to the
socket. Downloads break the assumption. A version's content is whatever the
user uploaded, which the spec caps at gigabytes (16.3), and the same is true
on the client side, where `HttpClient` buffers an entire response into a
`std::string` under a 16 MiB ceiling.

Buffering a download on the server means one request holds the whole file in
memory, and eight concurrent downloads of a 4 GiB file hold 32 GiB. That is
not a tuning problem; it is a server that falls over on its intended
workload. Spec NFR-03 says the same thing about hashing, and it applies here
for the same reason: SyncBox is expected to handle files larger than RAM.

The client side has a second problem beyond memory. Spec 12.4 requires a
download to land in a temporary file, be verified, and only then be renamed
into place. A client that receives into a string and writes it out afterwards
has already paid the memory cost before the first byte reaches disk.

## Decision

**Responses may name a file instead of carrying a body, and the transport
streams it.**

`Response` gains `file_path` and `file_size`, set through `Response::file()`.
When `file_path` is set the Beast session builds a `response<file_body>`,
which reads blocks from disk as the socket drains, and `Response::body` stays
empty. `content_length()` reports the right number either way, so a handler
and a logger do not have to care which kind they hold.

Three details follow from this and are not incidental:

- **HEAD never opens the file.** The length is already known from
  `file_size`, so a HEAD of a download answers from metadata alone.
- **The request timeout does not apply to a file write.** Thirty seconds is
  right for a metadata call and wrong for a gigabyte over a domestic
  connection; the socket write still fails promptly if the peer stops
  reading, which is the condition the timeout was really guarding.
- **The path is never client-derived.** It comes from a storage key the
  server built from a validated UUID and a validated digest (ADR-015). A
  response that streams an arbitrary path would be an unbounded file read.

**On the client, `download_to_file()` streams into a file the caller names.**

It uses Beast's `buffer_body` rather than `file_body`, which looks like the
more obvious choice. The reason is that the destination cannot be decided
until the status line has been read: a 404's body belongs in a string the
caller can print, not in the file it asked for. `file_body` binds to a path
before the first byte arrives and cannot make that choice. `buffer_body`
hands the body over in blocks and lets the client route them.

Each attempt truncates the file before writing, so a retry cannot splice two
partial bodies together.

## Alternatives considered

- **Raise the response ceiling and keep buffering.** Rejected: it does not
  change the shape of the problem, only the size of file at which the server
  runs out of memory.
- **Chunked downloads, mirroring the upload protocol.** Rejected for now. The
  server can stream a response of any length, and HTTP already frames it;
  adding a client-driven chunk protocol on the download side would be a
  second resume mechanism to maintain for a case that ranged requests solve
  better. Range support is the natural next step and is not in M5.
- **A callback body (`std::function<bool(std::span<char>)>`) on `Response`.**
  More general, and it would let a handler generate content lazily. Rejected
  because nothing needs it: every large response this server has is a file,
  and a path is simpler to reason about and impossible to leave dangling
  across a thread.
- **`file_body` on the client, with a separate HEAD to learn the status
  first.** Rejected: two round trips for every download, and the status can
  still change between them.

## Consequences

- Server memory no longer scales with file size on downloads.
- A `Response` now has two mutually exclusive body sources. `streams_file()`
  and `content_length()` exist so no caller has to remember which.
- A handler that sets `file_path` promises the file exists and is readable.
  When it is not, the transport logs it and answers 500, because at that
  point the status line has not been sent and the metadata was wrong.
- Downloads bypass `max_response_bytes`; `max_download_bytes` bounds them
  instead, and defaults to unlimited.

## References

- Spec 12.4 (safe file application), 16.3 (transfer safety), NFR-03.
- [ADR-010](ADR-010-http-transport-and-handler-interface.md) — the handler
  interface this extends.
- [ADR-015](ADR-015-chunked-uploads-and-blob-lifecycle.md).
