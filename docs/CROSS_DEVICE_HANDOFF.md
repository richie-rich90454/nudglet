# Cross-Device Handoff

Cross-Device Handoff sends a user-selected set of files or typed content between paired Nudglet desktops on a private local network. It uses a short-lived, authenticated, encrypted session and a receiver-controlled private staging area. It does not use DNS, a proxy, relay, or cloud service.

## Prepare the outgoing selection

Add local files or images with the pickers, type text or an HTTP(S) link, or paste clipboard text into the typed-content editor. Clipboard paste targets that editor only. **Add latest dashboard result to review** captures a bounded snapshot only after the button is pressed and wraps it as JSON. Neither source enters the transfer until it has been added to the review queue.

Review every item name, size, type, and privacy class. The queue allows at most 32 drafts; text is limited to 64 KiB, URLs to 4 KiB, and an individual local file/image to 256 MiB. Each payload must fit the handoff limits, and the total offer is capped at 512 MiB. Restricted items cannot be sent. Adding, removing, or clearing items resets send consent.

The privacy selector is a user classification. It does not inspect a file's contents or make a privacy judgment. Sensitive items require a separate confirmation in addition to ordinary send consent.

## Pair and send

On the receiving desktop, choose a private numeric interface address and start the receive workflow. Share the generated one-use QR invitation with the intended sender. It is a bearer secret: it expires, is removed when the session ends, and should not be posted or saved.

On the sending desktop, paste the invitation, read its QR image, or choose **Camera…** to scan locally. Live camera scanning is available on Windows desktop builds through Media Foundation; Linux and macOS can paste an invitation or scan a local image. It tries available cameras, uses a mode no larger than 1280 by 720, scans at up to four frames per second, and stops after 15 seconds or 60 frames. Frames stay in memory and are cleared after use; no video is recorded. Camera permission or device errors are reported locally. The scan only fills the invitation field. Review it, select the files, and explicitly authorize sending before pairing. During pairing, compare the displayed six-digit safety code with the intended receiver in person. Review the receiver identity, the exact selected offer, and the privacy labels, then explicitly confirm sending. The peer must separately accept the offer. A changed selection clears consent.

The receiver writes approved payloads into private staging, checks each exact byte count and SHA-256 digest, and commits only after integrity checks. The chosen destination uses no-overwrite publication; existing files are preserved. Received content is not opened or executed by the workflow.

## Limits

- Up to 256 payloads, 256 MiB per payload, and 512 MiB total.
- Pairing and transfer invitations are short-lived and one-use.
- The built-in transport accepts private IPv4, IPv6 unique-local, and scoped link-local numeric addresses. DNS names, public addresses, proxies, relays, and cloud services are not used.
- Firewall policy can block direct LAN traffic. A selected source file may reside on mounted network storage even though the application itself opens only the selected path.
- Cancellation closes the active session and discards uncommitted receiver staging.

The **Send selected content** action sends only items explicitly selected after review. Adding clipboard text or a dashboard result never sends it automatically.
