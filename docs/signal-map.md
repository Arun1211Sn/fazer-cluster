# Bike signals → AAOS vehicle properties

Source bike: **Yamaha Fazer v1** (FZ16 platform, 153 cc, air-cooled, carburetted).

There is no CAN bus on this machine. The FZ16 service manual's wiring diagram
shows the instrument connector carrying `VCC, SGND, GND, SPEED, TC, TACHO,
FUEL +, FUEL -`, which tells us the shape of what we can read:

| terminal | what it is | how the ESP32 reads it |
| --- | --- | --- |
| `SPEED` | speed sensor pulse. `VCC`/`SGND` sit beside it, so it is a powered 3-wire Hall sensor, not a reed switch | edge-count on a GPIO, pulses → frequency |
| `TACHO` | pulse train from the CDI | edge-count on a GPIO, frequency → rpm |
| `FUEL +/-` | resistive float sender | voltage divider into an ADC channel |
| `GND`, `SGND` | chassis / sensor ground | common reference |

Indicator lamps (neutral, turn, high beam) are plain switched 12 V lines in the
harness rather than cluster terminals, so they are read as discretes.

**None of the scaling constants below are known yet.** The FZ16 manual does not
publish pulses-per-revolution for the speed sensor, pulses-per-revolution for the
tacho, or the fuel sender's resistance curve, and the sibling Fazer FZS600/FZS1000
manuals disagree with each other (~4-10 Ω full, ~90-100 Ω empty). They have to be
measured on the bike. Every one of them is therefore a runtime-settable constant
in NVS, not a compile-time literal - see `calibration` in the protocol doc.

## Property mapping

Chosen to match what [[aaos-rpi5-can-map]] already established, so the VHAL side
ports across rather than being reinvented. Units are the AAOS ones, which are not
the ones a rider thinks in: speed is **m/s**, fuel is **ml**, odometer is **km**.

| signal | source | AAOS property | unit |
| --- | --- | --- | --- |
| road speed | `SPEED` pulses | `PERF_VEHICLE_SPEED` | m/s |
| engine speed | `TACHO` pulses | `ENGINE_RPM` | rpm |
| fuel remaining | `FUEL` ADC | `FUEL_LEVEL` | ml |
| fuel capacity | constant (12 L) | `INFO_FUEL_CAPACITY` | ml |
| distance | integrated speed, persisted | `PERF_ODOMETER` | km |
| gear | **estimated**, see below | `CURRENT_GEAR`, `GEAR_SELECTION` | enum |
| neutral lamp | discrete | confirms gear 0 | - |
| turn signals | discrete L/R | `TURN_SIGNAL_STATE` | enum |
| high beam | discrete | `HIGH_BEAM_LIGHTS_STATE` | enum |
| headlight | discrete | `HEADLIGHTS_STATE` | enum |
| ignition | discrete | `IGNITION_STATE` | enum |

Deliberately absent: coolant temperature (the engine is air-cooled, there is no
sensor), and anything HVAC, door, window, seat or parking-brake related. A bike
has none of it, and publishing fabricated values for properties the cluster might
read is worse than leaving them unsupported.

## Gear estimation

The FZ16 has no gear position sensor - only a neutral switch. Gear is therefore
*derived*, from the ratio of engine speed to road speed:

    ratio = rpm / (speed_kph or epsilon)

Each gear occupies a distinct band of that ratio because the final drive and
primary reduction are fixed. The bands are learned during calibration rather than
hard-coded: ride each gear at steady throttle and record the ratio.

This is an estimate and must be presented as one. It is unreliable below roughly
10 km/h, during clutch slip, and mid-shift. The neutral lamp is authoritative
when lit and overrides the estimate; when the estimate is not trustworthy the
firmware reports gear 0 rather than guessing, and the cluster shows "-".

## Electrical reality

The bike is a 12 V system that spikes well above that, and the ESP32 is 3.3 V and
not tolerant of it. Nothing in the harness connects to a GPIO directly:

* `SPEED` and `TACHO` go through optocouplers, which also break the ground loop.
* `FUEL` goes through a divider sized for the sender's range, clamped to 3.3 V.
* Discrete 12 V lamp lines go through optocouplers.
* Power comes from a buck converter off the battery, not from the cluster's `VCC`.

The tacho line in particular sits near the ignition coil and carries the dirtiest
signal on the bike; expect to need an RC filter ahead of the optocoupler and
debouncing in software.
