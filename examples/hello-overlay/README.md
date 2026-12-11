# Two containers over an overlay base

[`run.sh`](run.sh) makes a directory an overlay base (`workspace overlay create`), starts two containers that
attach it with `overlays:`, and checks that each sees its own write and not the other's. The directory is
copied into the service, so edits made in a container stay in that container's private upper: the base on disk
never changes.

An overlay folder's upper is volatile until #116 (a store loss takes its changes): this example writes nothing
that matters outside the container. For the same reason the folders keep no shadow that proves them clean, so
their containers are removed with `rm --discard` rather than `rm`.
