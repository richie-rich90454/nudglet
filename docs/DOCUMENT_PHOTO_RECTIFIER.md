# Document Photo Rectifier

The Document Photo Rectifier is a local, review-first workspace for straightening one selected document photograph. It decodes one bounded raster, lets you request heuristic corner suggestions or select four corners clockwise from the top-left, and produces an in-memory perspective-corrected preview. You can refine corners by dragging them and adjust orientation, coarse illumination normalization, near-white cleanup, and separate top- and bottom-edge sag approximations.

Corner suggestions are only starting points. Inspect the source and result images before confirming review. Export stays disabled until a complete result can be displayed and the review checkbox is selected. Changing any correction option or corner clears the prior preview and its acknowledgment, so the export must be regenerated and reviewed again. Cancellation and processing errors retain no partial result and keep the export gate closed.

The workspace accepts one local PNG, JPEG, BMP, TIFF, or WebP image up to 64 MiB, 16 million pixels, and 8,192 pixels on either side. PNG and PPM exports create a new local file with exclusive creation and exact byte read-back; they never replace an existing destination. The source remains unchanged, and exports omit source metadata including EXIF, ICC profiles, and embedded credentials.

The curvature controls implement only a user-set inward half-sine approximation on the top and bottom edges, each bounded to 15% of estimated page height. The tool does not infer page orientation from text, measure arbitrary page surfaces, or recover detail lost to blur, shadows, or occlusion. Illumination normalization addresses a coarse background field; near-white cleanup can remove pale marks or text. Inspect the preview for unwanted changes before saving.

Desktop workflow tests inject file selections and scripted decode, detection, and rectification callbacks through `DocumentPhotoRectifierWorkspaceDependencies`. They exercise review acknowledgment, option-driven preview invalidation, cancellation and error result gates, and safe export without opening native file dialogs. These are authored test sources; they have not been executed.
