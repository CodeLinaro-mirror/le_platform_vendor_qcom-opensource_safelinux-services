# PSAIL Monitor Control Package

## Purpose

This package provides a privileged HLOS control service for requesting the
PSAIL monitor profile used during HGY low-power flows. It supports the
`default` and `none` profiles and transports requests through the existing
LRMC/PIL-RM and AOP QMP path.

## Components

- `psail-mon`: long-running systemd-managed daemon.
- `psail-monctl`: command-line client for the local daemon socket.
- `psail-mon.service`: systemd unit that starts the daemon after `pil-rm.service`.

## Commands

psail-monctl status
psail-monctl set none
psail-monctl set default

Example responses:

OK requested=default transport=not-sent daemon_epoch=<epoch> applied=unknown
OK requested=none transport=delivered daemon_epoch=<epoch> applied=unknown


