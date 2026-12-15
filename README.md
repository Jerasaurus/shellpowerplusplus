## Shellpower ++
Hello!

WELCOME to shellpower plus plus
This project is a crossplatform port of the orginal sscp [shellpower](https://github.com/sscp/shellpower) with additional features such as auto array layout, a physical bypass diode model, a Darwin–Adelaide route simulation and a bypass diode placement optimiser.
<img width="1469" height="887" alt="Screenshot 2025-12-21 at 11 59 57 AM" src="https://github.com/user-attachments/assets/6af733d7-d40d-4f50-817b-1594add23813" />

## What's new
- **Bypass diode models**: choose the diode in the Sim tab — fixed drop (old behaviour), Nexperia PMEG045T100EPE Schottky (from Nexperia's SPICE model), ST SPV1001N30 or TI SM74611 smart diodes. Cells get a reverse-bias model, so a diode only turns on when its segment really needs it, and shaded cells can bypass themselves if their breakdown voltage is low.
- **Diode losses and hotspots**: results show diode forward and leakage losses, the worst cell hotspot (W), and a warning when a segment's voltage exceeds the diode's rating.
- **Wiring resistance**: set wire resistance (mOhm/m) and lead length per string; long jumps between cells are counted as wire.
- **TPEE SEC-B175-10A MPPT model** from the datasheet (losses vs current and voltage, input limits).
- **Route simulation (Darwin → Adelaide)**: drives the real route with the road's direction, the sun at the car's actual position and race clock (ACST), control stops, and tilted static charging before 08:00 and after 17:00. Use a constant speed, an hourly profile, or your strategy's race log. **Speed Sweep** compares 70/80/90 km/h (+ profile / log).
- **Bypass diode optimiser**: places diodes on every string for the most race energy, up to your diode budget, and reports the gain vs no diodes and vs evenly spaced diodes.
- **Updated LONGi preset** (182 × 96 mm half-cell, 28.5% bin) and a fix to the sun clock (+9:30 on the race route).

## Installation
Download the release for your computer over in [releases](https://github.com/traylorchar1/shellpowerplusplus/releases/latest)

## Usage

1) OBJ or STL works, not STEP, but if you can export from cad as OBJ it would be ideal


### 2) Linux

```bash
cd Downloads # or wherever you downloaded the executable
chmod +x shellpower-linux-x64
./shellpower-linux-x64
```
### 2) Mac
Download `shellpower-macos-arm64` (Apple Silicon: M1/M2/M3/M4). Then open the Terminal application:
```bash
cd Downloads # or wherever you downloaded the executable
chmod +x shellpower-macos-arm64
xattr -d com.apple.quarantine shellpower-macos-arm64
./shellpower-macos-arm64
```
The `xattr` line removes macOS's download quarantine; without it macOS will refuse to open an unsigned app.
## 2) Windows
```bash
#double click!
.\shellpower-windows-x64.exe
```
3) click "Load mesh file" and import your body! This needs to be an OBJ OR STL
4) transform so the array surface is facing up ( y axis or the green arrow), MAKE SURE SCALE IS SET SO THE SIZE DISPLAYED IS IN METERS
5) go over to cells, (your view will change to vertical, set `Target` to how many sqm of array you want to try and fit on the car.
6) Dont change any of the checkboxes from defaults and hit `Run Auto-Layout`
7) Go over to simulate, and you can drag around the `hour` slider to see the array preformance at instantious points during the day.
8) To get a time averaged sim, hit `Run Daily Simulation`

### Bypass diode workflow
1) Place cells and wire your strings (Cells and Wire tabs).
2) In the Sim tab pick the **Diode** (PMEG045T100EPE is the default) and check the battery voltage and MPPT.
3) In the **ROUTE** section, either set a speed or click **Load race log CSV** (see format below).
4) Click **Run Route Simulation** to see race energy, per-day energy, diode losses and hotspots.
5) Click **Optimise Diodes (replaces all)**. `Max diodes` is your budget; `Min gain` stops adding diodes once the next one is worth less than that many Wh over the race.
6) Save with **Import tab → Save Project** (`.shp`). The file keeps cells, wiring, diodes, the race log link and settings. Rewire and optimise again to compare layouts.

The cell reverse-bias values (`Rev Rsh`, `Rev Vbr`, `Rev a`, `Rev m`) are placeholders until you measure your cells. Back-contact cells typically break down at only a few volts (try `Rev Vbr` ≈ 4–5 V); run the optimiser at a couple of values to see how much it matters.

### CSV formats
**Race log** (your strategy's hourly output; header names are what matter):
```
race_day,local_hour,status,start_km,end_km,...,solar_in_wh
1,2027-08-22 08:00,driving,0.0,87.6,...,481.1
2,2027-08-23 07:00,charging,778.7,778.7,...,628.4
```
Hours marked `charging` where the car doesn't move are treated as static charging (tilted up to `Tilt max`). If `solar_in_wh` is present, the results show it next to the simulated energy per day.

**Hourly speed profile**: one `hour,km/h` line per driving hour (8 to 16).

**Custom route**: one `lat,lon` line per point from Darwin to Adelaide (e.g. a GPS track). Without one, a built-in town-to-town route is used.

## Credit
Credit to DC for the orginal C# project! [https://github.com/sscp/shellpower](https://github.com/sscp/shellpower)
