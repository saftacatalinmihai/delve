# Marshal Stream

A standalone C99 library for replicating fixed-layout data over nonblocking
IPv4 UDP on Linux. It depends only on libc and libzstd. From the project root,
`make build/libmarshal_stream.a` builds the archive without raylib or the game.
Link it with `-Ilib/marshal_stream build/libmarshal_stream.a -lzstd`.

## Data contract

Both applications must agree on byte order, field types, offsets, sizes and
schema ID. Change the ID whenever a field's meaning or layout changes.
Use contiguous pointer-free data, initialize padding, and only include fields
that every peer is allowed to see. With Marshal, select known allocations
after binding the schema locally. A handle's process-local pointers, allocator
metadata and disk recovery records do not belong on the wire.

The codec works on frames up to 1 MiB. `ms_encode` returns the number of
encoded bytes or zero on failure. Supply a destination of at least size + 1.
Pass NULL as the baseline for a complete frame. `ms_decode` requires the same
baseline and original byte count. Discard its destination on failure. Standalone
calls create short-lived Zstd contexts. The UDP stream reuses its contexts.

## Event loop

- Open one stream with `ms_open`. Pass NULL and a port to host, or a numeric
  IPv4 address and port to join. Slot 0 belongs to the host. The host's slot
  limit includes itself. A client's slot limit must cover every possible ID.
- Call `ms_poll(stream, monotonic_seconds)` before simulating. Use one thread
  for a stream. The library never sleeps or calls the application.
- On the host, read `ms_input` for each nonzero slot. A new connection ID
  means the slot was reused. Interpret the latest input as held state. Use
  a sequence number for edge events such as jump. Validate input, simulate,
  then call `ms_publish` once for all clients.
- On each client, call `ms_send` every tick, including while connecting.
  The library sends the handshake and returns the last decoded tick in
  subsequent packets. Check `ms_stats` for assigned slot and tick. Validate
  the data returned by `ms_latest` before using it. Copy it to working memory
  before the next poll. Calling `ms_close` disconnects and frees storage.

## Transport

A session challenge precedes world transfer. A snapshot fits into one or more
datagrams of at most 1,200 bytes including a 40-byte application header.
Keyframes use Zstd level 1 or raw bytes, whichever is smaller. Deltas contain
the changed 16-byte blocks and their 16-bit indices. Above 447 bytes the encoder
also tries Zstd. Very dense changes fall back to a complete frame.

Each stream keeps 32 previous frames. The host encodes once per distinct
acknowledged baseline. Old or incomplete updates never replace a complete
snapshot. Initial joins and expired baselines receive repeated fragments of a
frozen keyframe. Input becomes neutral after 250 ms of silence. After four
seconds without updates the client rejoins, and silent peers expire on the host.

Use on a trusted LAN. Traffic is unencrypted and peers are unauthenticated.
This protocol provides latest-state replication. It does not guarantee delivery
of each input, provide congestion control, or handle NAT traversal. Keep the
simulation rate and total upload within the host's capacity.
