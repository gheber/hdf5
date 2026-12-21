# M6 extent reader checkpoint

The engine passes the commit's page geometry to `read_node_with_extents` at every level. A level-one
version 2 node may mix child pointers with native or pinned Onion extents. Its parent and
children can still use version 1. Each extent covers 256 pages of 4096 bytes. A lone extent
in slot zero stays at height two: only a **child** can collapse into the root.

Reads and export add `(p % 256) * 4096` to the extent offset for logical page `p`.
Even for a one-byte read, the entire span must fit the pack payload (excluding checksums)
or the bound sidecar. Native reads check the selected page's CRC. Sidecar reads check the
binding ID, size and version and use the configured digest policy. Errors never fall through
to base bytes or zeros.

Writers do not promote pages. Rebuild can retain or discard whole extents. Publication
refuses edits and partial trims that require demotion with `unsupported`, before updating the ref.
