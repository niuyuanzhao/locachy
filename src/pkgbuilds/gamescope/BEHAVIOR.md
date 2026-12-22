# gamescope live-geometry ConfigureNotify patch

## Behaviour

The `gamescope` package applies `configure-live-geometry.patch` over the official Arch `gamescope` recipe.

In gamescope 3.17.3 (upstream commit `c9bd95e340`, PR #2629), `configure_request()` compares an incoming `ConfigureRequest` against the cached `w->xwayland().a` attributes and emits a synthetic `ConfigureNotify` using those cached dimensions when it considers the request a no-op. When gamescope has just issued an asynchronous `XResizeWindow()` (for example resizing Steam Big Picture's initial `1280x800` window to a larger fullscreen output such as `1920x1200`), `w->xwayland().a` still holds the old size until Xwayland echoes back `ConfigureNotify`. A client `ConfigureRequest` processed in flight causes gamescope to emit a stale synthetic `ConfigureNotify(1280, 800)` after the real `ConfigureNotify(1920, 1200)`, leaving the client rendering only in the top-left corner while gamescope ignores its own `send_event` and treats the window as fullscreen.

`configure-live-geometry.patch` queries `XGetWindowAttributes()` before `XConfigureWindow()` in `configure_request()` (matching `DetermineAndApplyFocus()`'s live-geometry read), compares the request against the live server attributes, and populates any no-op synthetic `ConfigureNotify` with those live dimensions. Drop this overlay once upstream fixes the stale cached geometry in `configure_request()`.

## Verification

```sh
src/tools/test-gamescope.sh
```

References: [gamescope](https://github.com/ValveSoftware/gamescope), [commit `c9bd95e340`](https://github.com/ValveSoftware/gamescope/commit/c9bd95e340), [Arch recipe](https://gitlab.archlinux.org/archlinux/packaging/packages/gamescope).
