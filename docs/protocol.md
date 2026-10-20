# ESP32 → head unit telemetry protocol

The ESP32 runs a **SoftAP** and the phone joins it. That is the shipping
arrangement because a bike has no infrastructure: no router, no DHCP server, no
internet. A station mode is kept behind a config flag for bench work.

    SSID      FazerCluster
    IP        192.168.4.1     (ESP32, the AP's own address)
    transport UDP broadcast to 192.168.4.255:7701
    rate      20 Hz for motion signals, on-change for discretes

## Why UDP broadcast and not TCP

The head unit is a *display*. A frame that arrives late is worse than one that
never arrives: a cluster showing a speed from 400 ms ago is lying. UDP drops the
stale frame and sends the next one 50 ms later, which is the correct behaviour
here. TCP would retransmit and head-of-line block, turning a dropped packet into
a visible stall in the needle.

Broadcast, rather than unicast, so the ESP32 needs no knowledge of the phone -
nothing to pair, nothing to reconnect, and a second listener (a laptop sniffing
during development) costs nothing.

The cost is that delivery is not guaranteed and packets can arrive out of order.
Both are handled by the sequence number: the receiver discards any frame whose
`seq` is older than the newest one seen, and treats a gap as a dropped frame
rather than an error.

## Frame format

Fixed 32-byte little-endian struct. Fixed layout rather than JSON because this
is parsed in a VHAL at 20 Hz, and a struct costs no allocation and no parser.

```
offset size field          meaning
0      4    magic          'F','Z','C','1'  (0x31435A46 LE)
4      2    version        protocol version, currently 1
6      2    flags          see below
8      4    seq            monotonic, wraps; for ordering and loss detection
12     4    uptime_ms      ESP32 uptime, for freshness independent of phone clock
16     2    speed_cms      road speed, cm/s        (0..65535 → 0..655 m/s)
18     2    rpm            engine speed, rpm
20     2    fuel_ml_div10  fuel remaining / 10 ml  (0..65535 → 0..655 L)
22     1    gear           0 = neutral/unknown, 1..5 = gear, 0xFF = not estimable
23     1    reserved
24     4    odo_m          trip/total distance, metres
28     4    crc32          over bytes 0..27
```

`flags` bits:

```
0x0001 ignition on        0x0010 turn signal left
0x0002 engine running     0x0020 turn signal right
0x0004 neutral lamp       0x0040 headlight on
0x0008 gear estimate OK   0x0080 high beam
0x0100 speed signal valid 0x0200 tacho signal valid
0x0400 fuel signal valid  0x0800 calibration incomplete
```

The `*_valid` bits matter more than they look. A silent sensor and a genuine
zero are the same number on the wire, and a cluster that shows 0 km/h because a
wire fell off is dangerous. The firmware clears the valid bit when it has seen no
edge within the timeout for that signal, and the VHAL must publish the property
as unavailable rather than as zero when the bit is clear.

`calibration incomplete` is set whenever any constant is still at its default.
It exists so the head unit can say "uncalibrated" instead of quietly showing
numbers derived from guessed pulse counts.

## Calibration channel

Constants live in NVS on the ESP32 and are settable at runtime, because none of
them can be known before the bike is instrumented:

| key | meaning | default |
| --- | --- | --- |
| `spd_ppr` | speed sensor pulses per wheel revolution | 1 |
| `wheel_mm` | rolling circumference, mm | 1890 |
| `tach_ppr` | tacho pulses per engine revolution | 1 |
| `fuel_r_e` | sender resistance at empty, Ω | 100 |
| `fuel_r_f` | sender resistance at full, Ω | 7 |
| `fuel_cap` | tank capacity, ml | 12000 |
| `gear_r1..5` | rpm-per-kph ratio centre for each gear | unset |

Settable over UDP on port 7702 with an ASCII line, `SET <key> <value>\n`,
answered with `OK <key> <value>` or `ERR <reason>`. ASCII here, not a struct,
because this path is typed by a human during setup and is not on the hot path.

`GET <key>` reads one back, `SAVE` commits to NVS, `DUMP` prints all of them.

## Testing without the bike

The firmware has a `sim` mode (`SET sim 1`) that synthesises a plausible ride -
accelerating through the gears, fuel draining, indicators blinking - so the whole
chain from wire protocol to VHAL to cluster can be exercised on the bench with no
bike, no transceiver and no sensors attached. This is the same trick as
`can-demo.sh` on the Pi 5, and it is what lets the head-unit work proceed in
parallel with the wiring.

## Android will not route to this AP by default

Found on the bench with a POCO M2 Pro joined to `FazerCluster`:

```
$ ip route get 192.168.4.1
192.168.4.1 via 100.97.109.104 dev rmnet_data1 table 1011 ...
```

The AP carries no internet, so Android never marks it validated and keeps the
mobile network as default. Traffic aimed at the ESP32 is routed out of
`rmnet_data*` where nothing answers, and the phone will also silently **leave**
the AP for any known network that does have internet - it rejoined the house
Wi-Fi the moment the ESP32 reset during a reflash.

Two consequences, both of which belong in the head-unit software rather than in
a bench workaround:

* The VHAL must **bind its socket to the Wi-Fi `Network` explicitly** -
  `ConnectivityManager.requestNetwork()` with a `NetworkSpecifier` for the AP,
  then `Network.bindSocket()` (or `bindProcessToNetwork()`). Without it the
  cluster sits blank while the ESP32 transmits perfectly happily, which is a
  miserable thing to debug from the symptom.
* The head unit should hold the network request for as long as projection is
  meant to be live, so Android does not wander back to a nicer-looking network.

For bench testing, turning mobile data off and reconnecting is enough.
