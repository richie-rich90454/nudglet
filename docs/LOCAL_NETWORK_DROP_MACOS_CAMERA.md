# Local Network Drop camera capture on macOS

Local Network Drop can scan a receiver's invitation QR code with the built-in or connected macOS camera. macOS asks for camera permission when the user starts a scan. If access is denied, allow Nudglet in **System Settings > Privacy & Security > Camera** and start another scan.

Capture uses AVFoundation and runs on a worker thread. The provider selects a camera format no larger than 1280 by 720, requests a maximum of four frames per second when the device supports it, and keeps at most one tightly bounded BGRA frame in memory before converting it to RGB24 for local QR decoding. It checks cancellation and the scanner's 15-second deadline while waiting for permission and frames. Camera output is never saved or sent. On shutdown, the provider detaches its callback, stops the capture session, drains the callback queue, wipes its temporary pixel buffer, and restores the device's prior capture format and frame durations.

The containing macOS application must provide an `NSCameraUsageDescription` entry in its signed application bundle. Keep that description focused on scanning the invitation QR code for Local Network Drop.
