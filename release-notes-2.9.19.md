# Action Man v2.9.19

**Built from the v2.9.18 console reports — download and FileKeeper fixes.**

## Fixed: a duplicate switchd could wipe live downloads

- The service now claims port 34279 **before** it touches anything on disk.
  A second copy (ELF-loader payload sent twice, or the app starting the
  service while an ELF-loader copy is still alive) used to run the startup
  sweep first: it deleted the running service's `jobN.part` files and could
  remove an archive that was about to be unpacked, then failed to bind and
  exited. The duplicate now exits immediately without touching the download
  folder or the Eglantine folders (v2.9.18 reports: 53 bind failures in 30
  consoles).

## Fixed: FileKeeper "filekeeper page unexpected (HTTP 530)"

- FileKeeper's origin answers 530/502/503/504 or drops the connection during
  its own hiccups (HTTP 530 was 117 of the filekeeper page failures in the
  v2.9.18 reports). The share page fetch now retries those (and 429/408, and
  connection resets/timeouts) twice with a short backoff, respecting Cancel.
- When it still fails the message is plain: "FileKeeper is having server
  trouble (HTTP 530) - try again in a minute". 404/410 keep their single
  retry and still exclude dead games.

## Fixed: duplicate downloads of the same link

- Pressing Cross on an option that is already downloading now returns the
  running job instead of starting a second worker for the same URL (v2.9.18
  reports showed the same dlarchive update started twice within 3 seconds,
  eating the 12 job slots until "too many active downloads").

## Fixed: block pages disguised as games

- A gateway/ISP block page that is compressed or otherwise slips past the
  file-signature check is now caught by its `Content-Type` (text/html,
  application/json, ...) and reported as "download gateway sent a web page
  instead of the game (blocked on this network?)" instead of a misleading
  "archive could not be opened".

## Log hygiene

- The first status poll at app boot (before switchd has bound its port) is
  logged as "waiting for the console service" instead of "status failed (1):
  connect failed (61)" — that line appeared in 445 of 751 v2.9.18 reports.

- Version 2.9.19 (`contentVersion` `02.009.019`).
