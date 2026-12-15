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
- **Simpler Sim tab**: two buttons, **Route power** and **Optimise bypass diodes**, with results underneath. Everything else (MPPT, diode type, wiring, reverse bias, single-instant and one-day sims) is under **Show advanced settings**.
- **Built-in WSC 2027 race scenario**: the Darwin → Adelaide GPX track (3,024 km), the team's clear-sky speed plan from simtool (22–25 Aug 2027: driving, the 9 control stops, morning and evening charging with the array tilted), and NASA POWER clear-sky weather along the route (sunlight and air temperature, 2005–2024 average). The sun is computed at the car's actual position and race clock (ACST), with the car pointing along the road.
- **Bypass diode optimiser**: works on your wiring as it is. It keeps adding the diode placement that raises route energy the most (a diode can cover just part of a string) until no placement helps or the budget runs out, then fine-tunes segment boundaries and removes any diode that costs more than it gains. If nothing helps, the report says why.
- **Project save fix**: reopening a saved project no longer loses the cells, wiring and diodes.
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
7) Wire your strings in the Wire tab.
8) Go over to Sim and click **Route power** for the race energy, or **Optimise bypass diodes** (see below). The hour slider and one-day sim are under **Show advanced settings**.

### Route power and bypass diodes
1) Place cells and wire your strings (Cells and Wire tabs).
2) Open the Sim tab. The top shows what will be simulated: route, race plan, weather and your array.
3) Click **Route power**: energy into the battery over the race, split into driving, control stops and charging, per day, plus diode losses and the worst cell hotspot.
4) Click **Optimise bypass diodes** (PMEG045T100EPE by default; change it under advanced settings). It replaces all diodes on the wired strings. `Max diodes` is the budget. The report shows the gain over no diodes and over the same number of evenly spaced diodes, and route energy at each diode count, so you can see where extra diodes stop paying off. The exact cell ranges are on **Wire tab → Export Spec Sheet**.
5) Save with **Import tab → Save Project** (`.shp`). The file keeps the mesh, cells, wiring, diodes and settings. Rewire and optimise again to compare layouts.

The cell reverse-bias values (`Rev Rsh`, `Rev Vbr`, `Rev a`, `Rev m`, under advanced settings) are placeholders until you measure your cells. Back-contact cells typically break down at only a few volts (try `Rev Vbr` ≈ 4–5 V); run the optimiser at a couple of values to see how much it matters.

Energy is computed for cells at their real temperature (air temperature plus heating from sunlight, NOCT 45 °C), so it is lower than a model that keeps cells at 25 °C.

### Changing the race scenario
Under **Show advanced settings → RACE SCENARIO**:
- **Load plan CSV**: a new `speed_vs_time.csv` from `simtool optimize` (or an hourly race log, below). **Built-in plan** switches back.
- **Constant speed**: drive at one speed with the plan's control stops; **Compare 70/80/90 km/h + plan** runs all of them.
- **Load route CSV**: one `lat,lon` line per point, Darwin to Adelaide. **Built-in route** switches back.
- **Step**: simulation time step, 60 min by default. Hourly is about 3× faster than 10 min and within about 1% on race energy; use a shorter step for a final check.
- **NASA clear-sky weather** off: use the simple clear-sky model with the `Irrad.` and `Ambient` values instead.

To rebuild the built-in scenario after re-running simtool:
```bash
python3 tools/gen_wsc_data.py wsc_darwin_adelaide.gpx speed_vs_time.csv clearsky_aug_2005_2024.json > src/wsc_data.c
```

**Hourly race log** (the older format, still accepted by Load plan CSV; header names are what matter):
```
race_day,local_hour,status,start_km,end_km,...,solar_in_wh
1,2027-08-22 08:00,driving,0.0,87.6,...,481.1
2,2027-08-23 07:00,charging,778.7,778.7,...,628.4
```
Hours marked `charging` where the car doesn't move are static charging (tilted up to `Tilt max`). If `solar_in_wh` is present, the results show it next to the simulated energy.

## Credit
Credit to DC for the orginal C# project! [https://github.com/sscp/shellpower](https://github.com/sscp/shellpower)
