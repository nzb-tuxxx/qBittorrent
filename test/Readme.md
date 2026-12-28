# Test suite

To run tests, add `-DTESTING=ON` argument when invoking cmake, then build the app as usual. \
After building, run `cmake --build <build> --target check` where `<build>` is your cmake build directory.

## Torrent streaming

The Ubuntu workflow tests the headless libtorrent 2.1.3 AppImage with two
loopback peers. The test generates a torrent with a file boundary inside a
piece, leaves a gap in the middle of the second file and checks that two
readers get the correct bytes when a peer fills the gap. It also checks
cancellation, out-of-range responses and the final upload state.

### Manual playback check

Use the Ubuntu x64 artifact with `GUI=OFF` and libtorrent 2.1.3. Give the
AppImage execute permission and start it with a separate test profile and
unused WebUI and peer ports. Use a public torrent authorized for sharing,
such as a Big Buck Bunny release distributed by its creators. Keep the
download incomplete long enough to seek by temporarily limiting its rate.

Use the WebUI session cookie for the test profile in a private Netscape
cookie file. Set `base` to the WebUI origin, `hash` to the torrent hash and
`index` to the numeric video index from `GET /api/v2/torrents/files`.
Keep the cookie file out of logs and discard it after testing.

```sh
url="$base/api/v2/torrents/streamFile?hash=$hash&file=$index"
curl -I -b "$cookies" "$url"
mpv --no-config --cookies=yes --cookies-file="$cookies" --demuxer-readahead-secs=3 "$url"
```

1. Check that HEAD reports the complete file length and accepts byte ranges.
2. Start playback, seek near the end into missing pieces, then seek back.
   Verify that playback resumes with correct audio and video. Compare the
   requested areas with the WebUI piece map while the file is incomplete.
3. Close mpv during buffering. Verify that qBittorrent keeps downloading,
   then seeds according to its configured share limits. Replay the completed file.

The endpoint accepts one HTTP byte range per request, including suffix and
open-ended ranges. GET waits for the first piece before sending 200 or 206.
A malformed range returns 400 and a range outside the file returns 416.
Checking torrents and excluded files return 409. A 60-second stall returns
504 before the headers or closes the connection after streaming starts.
Retry with a new range at the first unread byte. The endpoint never starts,
stops or removes a torrent and does not change share limits.
