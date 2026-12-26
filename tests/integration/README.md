# Integration tests

Tests that exercise interactions between components (spec section 18.2):
client-to-server connection, authentication, upload and download, chunk
resume, metadata survival across server restart, WebSocket reconnect.

These require a running server and PostgreSQL instance and are therefore
kept separate from the unit suite.
