# ADR-019: UTF-8 everywhere for paths, and a timeout the client actually has

## Status

Accepted.

## Context

Writing the system tests the specification asks for (18.3, 18.4) turned up
two defects in code that had passed 549 tests. Neither was a subtle race;
both were a wrong assumption held consistently enough that nothing
contradicted it.

**A filename outside the active code page killed the client.**
`std::filesystem::path` holds wide characters on Windows, and `string()` and
`generic_string()` convert to the process's active code page. For a
character that code page cannot represent -- any CJK text under a Western
default -- the conversion throws. `RelativePath::relative_to` ended in
`generic_string()`, the scanner used it in nine more places, and nothing
caught the exception:

```
> syncbox-client scan <folder containing 中文.txt>
> echo $LASTEXITCODE
-1073740791          # 0xC0000409: unhandled exception
```

The reverse direction was wrong and silent. `path{some_utf8_string}` reads
those bytes in the code page too, so a correct UTF-8 path from the server
became a file with a mangled name rather than an error. The SQLite filename
went through the same conversion, and SQLite expects UTF-8.

**The client had no working request timeout.** `HttpClient` called
`stream->expires_after(config.request_timeout)` before every read and write.
Beast documents `basic_stream`'s timeouts as applying to **asynchronous**
operations only, and every call in the client is synchronous. The timer was
armed and never consulted. Measured: with a three-second timeout and 257 of
2048 chunks uploaded, a pass had not returned after four minutes.

## Decision

**UTF-8 is the only narrow encoding this project uses for a path.**
`syncbox/utilities/path_encoding.hpp` holds `to_utf8`, `generic_utf8` and
`from_utf8`, and every conversion between a path and a narrow string goes
through them -- 31 call sites across `client/src` and `shared/src`. They are
`u8string()` and `path{u8string}` underneath, so they are correct by
construction rather than by care.

One exception, deliberate: `argv`. Command-line arguments arrive in the
active code page on Windows, because the program has `main` rather than
`wmain`, so a path built from `argv` is still interpreted that way. A
Unicode path typed on the command line therefore still does not work, while
one discovered by scanning or received from the server does. Fixing that is
a `wmain` change and is not this.

**The client bounds its reads and writes with `SO_RCVTIMEO` and
`SO_SNDTIMEO`.** Set on the socket once the connection is up, so every
synchronous path is covered at once -- including the streamed download,
which reads the body in pieces. This is a per-operation deadline, not a
whole-request one: no single send or receive blocks longer than
`request_timeout`. That is the right instrument for the failure it guards
against, a peer that goes quiet without closing, and a whole-request
deadline cannot be enforced around a blocking call anyway, because nothing
is watching the clock while it blocks.

**`connect_timeout` became real**, which meant making the connect
asynchronous so Beast's timer applies, and running the io_context inline so
the call still blocks from the caller's side.

## Consequences

- A refused connection is reported after about two seconds on Windows
  loopback, because the stack retries the SYN before admitting the port is
  closed. That is the platform, not the API: the synchronous connect was
  measured at 2042-2065 ms for the same case. `connect_timeout` must be set
  above it, or a refusal arrives as a timeout -- literally correct, rarely
  what the caller meant. Two tests that used 2000 ms now use 8000 ms.
- `request_timeout` is documented as per-operation rather than
  per-request, which is a narrowing of what it used to claim and a widening
  of what it actually did.
- Paths cost a conversion they did not before. It is a memcpy-shaped
  reinterpretation between `char8_t` and `char`, in the same place the old
  code already built a string.
- `tests/system/` exists because neither defect is reachable from a unit
  test: one needs a real filename on a real filesystem, the other needs a
  server that can be taken away mid-transfer.
