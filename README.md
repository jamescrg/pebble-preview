# Pebble preview

Shows Pebble watchfaces in the browser at their real pixel size, on every platform at once,
and redraws them about a second after you save a source file. No emulator, no install.

    python3 server.py        # then open http://localhost:8137

It finds every Pebble project in the folder next to this one (`--root` to look elsewhere,
`--port` to change the port).

## How it works

Each watchface's own `src/c/*.c` is compiled with `gcc`, unchanged, against the SDK's real
`pebble.h`, and linked with `shim/shim.c`, a small stand-in for the Pebble firmware that draws
into a framebuffer. The server runs one copy per platform and streams the frames to the page.
Fonts in `package.json` are rasterised the way the SDK does it; system fonts are read out of
the emulator's firmware image.

The page stands in for the watch and the phone: time, battery, connection, Quiet Time, steps,
Timeline Quick View, the watchface's settings (read from its Clay `config.js`), and any other
message keys such as the weather.

## What is and isn't exact

Text, rectangles and layout match the emulator pixel for pixel. Lines, circles and arcs match
except for the odd blended pixel on an edge. Black-and-white platforms don't dither greys.
Emery and gabbro use the system fonts at their basalt size.

Only the parts of the Pebble API the watchfaces here use are implemented (drawing, paths,
text, layers, timers, tick/battery/connection/health services, persist, AppMessage with
integer values). A watchface that needs more fails to link, and the page lists what is
missing; add it to `shim/shim.c`.

The phone side (`src/pkjs`) is not run. Check that, and anything timing-sensitive, on the
emulator or a watch before publishing.
