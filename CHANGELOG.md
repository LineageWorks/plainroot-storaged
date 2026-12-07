# Changelog

## Unreleased

- Cancel pending local mount and unmount requests when their D-Bus requester
  disconnects. Verify the requester is still present before systemd dispatch.
- Cover explicit polkit denial and requester disconnect in the isolated
  operation tests.
- Wake the service event loop for shutdown signals that arrive between bus
  dispatch and polling.
