# Share Check face detection

Share Check can optionally count likely frontal faces on selected local raster images and PDF pages. Face detection runs in the separately installed `nudglet-worker-face-detection` process. The desktop application does not load OpenCV.

## Enable the worker

Install the `local-face-detection` vcpkg feature or provide an OpenCV CMake package with the `core`, `imgproc`, and `objdetect` components, then build with `NUDGLET_ENABLE_OPENCV_FACE_WORKER=ON`. The build creates and installs the worker beside the application. If the worker is absent, Share Check keeps face coverage incomplete.

At runtime, select **Include local face counts** and choose a local OpenCV Haar cascade XML file. Nudglet does not download a detector or cascade. The selected cascade is size-limited and read by the worker as bounded in-memory XML.

## Processing and privacy

FFmpeg decodes still images in the existing bounded image path. PDF pages are rendered by the existing PDFium worker. Nudglet stages top-down RGB24 bytes in a private per-user temporary workspace and passes only that artifact, its dimensions, and the selected cascade path to the OpenCV worker. The temporary workspace is removed after the operation.

The worker returns dimensions, a count, and a completeness bit. It does not return face rectangles, crops, image bytes, names, or identity matches. Reports contain only `face` findings with opaque source tokens and occurrence counts. Source files are read-only.

## Bounds and interpretation

- The selected cascade is at most 16 MiB.
- A surface is at most 16 million pixels and 48 MiB of RGB24 data.
- One operation analyzes at most 32 image surfaces and 32 million aggregate pixels.
- The worker caps reported detections at 4,096 per surface. A capped result is incomplete.
- PDF pages or images skipped because of a bound, decoder error, worker error, or unsupported cascade keep face coverage incomplete.

The bundled workflow uses OpenCV's Haar cascade classifier with frontal-face settings. It can miss profile faces, small faces, occluded faces, and faces under unusual lighting or pose, and may produce false positives. A complete coverage flag means every bounded surface was processed by this detector; it does not mean the detector is accurate enough to prove that no face is present.
