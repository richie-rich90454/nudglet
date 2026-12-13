# HAR Timeline Explorer

Open the desktop **HAR Timeline Explorer** tab, choose a local HAR 1.2 JSON file, then select
**Analyze selected file**. Analysis is read-only: it does not modify the HAR, write a report file,
or contact any URL recorded in the capture. Use **Cancel** to stop file reading or JSON analysis;
cancelled work does not leave a partial report in the workspace.

The default report hides request URLs, methods, and MIME types. To include those source values,
turn on **Show request URLs, methods, and MIME types in the review** before analysis. The core
strips URL user information and fragments. Query values remain omitted unless **Also show URL query
values** is separately selected. Headers, cookies, request bodies, response bodies, and arbitrary
HAR metadata are never copied into the timeline report. Changing either privacy option clears an
existing report so the selected source-display policy takes effect only after another analysis.

The paged review includes both the chronological request timeline and original HAR request order,
HTTP status counts, resource type counts, timing phase totals and maxima, redirect chains, repeated
request groups, and HAR transfer accounting. Start offsets are relative to the earliest captured request. Byte totals preserve HAR's
distinction between transferred response body bytes, represented content bytes, and reported wire
bytes; these values are not packet-level network measurements.

The workspace uses the core defaults: 16 MiB input, 50,000 entries, 256 KiB per parsed string, JSON
depth 48, 750,000 JSON parser events, and a 16 MiB logical report limit. The core also enforces
harder ceilings. Files must be ordinary non-symlink files. Windows UNC paths and mapped remote
drives, and POSIX double-slash roots, are declined. Other network-backed mounted filesystems may
look like local paths to the operating system; the workspace does not perform a universal mount
type check. It never issues HTTP, DNS, or other network requests itself.
