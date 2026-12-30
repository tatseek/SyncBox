# System tests

Several client instances against one server (spec 18.3), over real sockets,
a real PostgreSQL and real files on disk. Skipped, not failed, when
`SYNCBOX_TEST_DATABASE_URL` is unset.

What separates these from the integration suite is what is allowed to move.
Here the server can be taken away and brought back, a device can work while
it is gone, and local input/output can fail. The assertions are about what
ends up on disk, because that is the only level at which "the devices agree"
is a claim about the product rather than about one of its layers.

| File | Covers |
| --- | --- |
| `test_multi_device.cpp` | Fan-out to three devices, a device joining late, and the fixture shapes of spec 18.4 |
| `test_recovery.cpp` | Working while the server is down, queued work surviving a failure, and local I/O that fails |

Run them with `ctest -L system`, or directly:

```powershell
.\build\windows-debug\bin\syncbox_system_tests.exe
```

They are slower than the integration suite -- about 90 seconds -- because
several of them wait for a client to give up on a server that is not there,
and one interrupts and resumes a 2048-chunk upload.

## Two defects these tests found

Both are fixed; both are recorded in
[ADR-019](../../docs/decisions/ADR-019-utf8-paths-and-socket-timeouts.md)
and [troubleshooting.md](../../docs/development/troubleshooting.md), and
both are now covered by tests here rather than by comments.

- **A filename outside the active code page crashed the client.**
  `generic_string()` narrows to the code page on Windows and throws on
  anything it cannot represent; `syncbox-client scan` died with 0xC0000409
  on a directory holding a CJK name. Paths now travel as UTF-8 in both
  directions. Covered by
  `MultiDeviceTest.AFilenameOutsideTheActiveCodePageRoundTrips`.
- **The client had no working request timeout.** Beast's stream timeouts
  apply to asynchronous operations only, and every read and write in
  `HttpClient` is synchronous, so `request_timeout` was a timer nothing
  consulted. A pass interrupted mid-upload had not returned after four
  minutes. The socket now carries `SO_RCVTIMEO` and `SO_SNDTIMEO`. Covered
  by `RecoveryTest.TheServerRestartingMidUploadResumesRatherThanStartingOver`,
  which also checks that exactly 2048 chunk PUTs are made for a 2048-chunk
  file -- resumed, not restarted.
