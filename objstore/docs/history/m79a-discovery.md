# M7.9a: offline slot discovery

From the repository root, set `B` to a new external build directory and `PREFIXES`
to the semicolon-separated install prefixes of aws-c-s3 and shared HDF5. On Linux:

```sh
cmake -S objstore -B "$B" -DCMAKE_BUILD_TYPE=Debug -DCMAKE_PREFIX_PATH="$PREFIXES" \
  -DOBJSTORE_WITH_S3=ON -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON \
  -DOBJSTORE_LIVE_S3_WRITE=ON -DOBJSTORE_LIVE_S3_SLOTS=ON \
  -DOBJSTORE_LIVE_S3_SMOKE=OFF -DOBJSTORE_LIVE_S3_READ=OFF &&
cmake --build "$B" -j3 &&
ctest --test-dir "$B" -R '^(bench_s3_discovery|native_s3_slots_.*)$' --output-on-failure &&
ctest --test-dir "$B" --output-on-failure &&
"$B/bench_s3_discovery" > "$B/discovery.csv"
```

The write and slot switches compile the [M7.8d transport](m7-writable-qualification.md)
and manual qualifiers. Do not run the qualifiers. The benchmark has no endpoint or
credential inputs. Each case uses a fresh IPv4 loopback emulator and unsigned requests.
Repeat the executable for another sample. The fixed sizes limit the number of connections
and worker threads retained by the emulator until shutdown.

* `setup` reserves the prefix, conditionally creates N distinct encoded refs directly
  through the transport, and opens a read-only slot store (one marker GET). It does not
  simulate N publications or create the referenced commits.
* `get_ref` measures one synchronous `s3_slot_store_t::get_ref` on that reader.
  `selected_slot` is zero for setup or absence. Checks require `not_found` for empty,
  otherwise the exact final body and scoped token. The emulator must see ordered GETs
  for 1 through N and a final missing key at N+1, with no HEAD or PUT.

`bench/s3_accounting.hpp` measures a serialized operation on a dedicated server.
Counts and body bytes come from its log, not a cost model. Request and response totals
exclude headers and include the terminal XML error. Response size is the payload the
emulator prepared, not proof of delivery. HEAD advertises a length but sends no body.
`elapsed_ns` uses the steady clock around the operation, excluding log extraction and
checks after return. CTest checks counts, payload sizes and results, never speed.
Timing includes local scheduling and connection handling. It does not predict service
latency or establish retention, consistency, or writable admission guarantees.
