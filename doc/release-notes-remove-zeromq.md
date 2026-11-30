Build system
------------

- External `libzmq` is no longer required. ZMQ notification support is now always
  compiled in via an in-tree ZMTP 3.x (`NULL` mechanism) `PUB` server (#TBD).
- The `-DWITH_ZMQ` CMake option, `NO_ZMQ` depends option, and `zeromq` vcpkg
  manifest feature have been removed.

ZMQ
---

- The built-in ZMQ publisher supports ZMTP 3.x `SUB` and `XSUB` clients using
  the `NULL` security mechanism.
- Supported bind endpoints are `tcp://<host>:<port>` (IPv4, bracketed IPv6,
  hostname, or `*`; port must be non-zero) and `ipc://<path>` / `unix:<path>`.
  `localhost` resolves to `127.0.0.1` directly; other hostnames require DNS
  lookups to be enabled (`-dns=1`). Network interface names (such as
  `tcp://eth0:28332`) and ephemeral port `0` are no longer supported.
- Concurrent subscriber connections are limited to 128 across all endpoints,
  with a 10-second handshake timeout.
- Setting `-zmqpub*hwm=0` now caps outbound queues at internal safety limits of
  100,000 messages and 128 MiB per subscriber (256 MiB total across all
  subscribers).
- When multiple notification topics share the same bind address, each topic's
  `-zmqpub*hwm` limit is enforced independently and matches `getzmqnotifications`.
