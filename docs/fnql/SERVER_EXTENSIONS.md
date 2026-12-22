# Experimental Linux server extensions

The first QLINUX-05 host runs one trusted native library on a dedicated
Quake Live server. The host is off by default. It works with retail qagame
and FnQL-game. The Python and minqlx bridge remains pending licensing review.

## Try the recorder

Build the Meson target `libql_extension_recorder.so` for the same CPU as
the server. In a shell where `BUILD` points to that build directory, run

```sh
install -d -m 700 "$HOME/ql-extensions"
install -m 600 "$BUILD/libql_extension_recorder.so" \
  "$HOME/ql-extensions/libql_server_extension.so"
export FNQL_SERVER_EXTENSION_DIR="$HOME/ql-extensions"
```

Start a dedicated server in that shell and load a map. The host uses only
the fixed filename in that directory. It rejects relative directories,
symlinked libraries, unexpected owners and group- or world-writable
directories or libraries. Keep the directory outside all game, download and
Workshop paths. Unset the environment variable before starting a server
that should run without the host.

Use the server console to run `ql_ext status`, `ql_ext send probe`,
`ql_ext unload` or `ql_ext reload`. The recorder logs transitions and
the first frame. `ql_ext send fail` asks this test extension to return an
error. The host unloads it and the match continues. Reloading during a
match sends the current map to the new instance.

## Contract and limits

The [C header](../../code/server/ql_extension.h) defines version 1.
Export `QL_GetExtension` and return a static, size-tagged function table.
Subscribe only to supported events. The host delivers map start and end,
completed simulation frames, client begin and drop, and explicit operator
messages on the server thread. Copy any event data needed after the call.
Return nonzero to remain loaded. A failed start must release its own resources.

Native code runs with the server's privileges. The 5 ms event budget is
checked after each callback returns. The host can unload a slow callback
or handle a reported failure. It cannot contain a native crash, stop a
hung function or protect secrets from a malicious library. Load only
trusted code.

The Linux tests exercise ABI and path rejection, event order, failure,
overrun and unload. On i686 and AMD64, the recorder ran with both game
modules. The ARM64 run used FnQL-game under QEMU. The remaining work
includes more events and actions, permissions, scheduling, storage and
lockstep comparisons. This API cannot grant Steam authorization.
