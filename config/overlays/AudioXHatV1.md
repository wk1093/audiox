# AudioX HAT v1 — Pinout & Bring-Up Reference

Hardware pinout and runtime initialization contract for the **AudioX HAT v1** PCB on Raspberry Pi 4 and Pi 5 with a stock (unmodified) `config.txt`.

**Status:** The build packages these stock-driver overlays. After passive boot
detection and persistent WebUI confirmation, AudioX claims both mute GPIOs LOW
and applies the matching overlay through configfs. It starts capture and silent
playback at 48 kHz, S32_LE, and 2 channels on Pi 4 or 8 on Pi 5. After both
streams report sustained progress for one second, it enables the appropriate
outputs. Lost stream progress or forgotten confirmation mutes them again.
Progress does not measure the electrical clock frequency. Hardware testing is
required before release. Forgetting confirmation leaves the overlay loaded but
muted until reboot; reconfirming restarts stream validation.

On Pi 4, the stock I2S driver programs clock-consumer mode in `hw_params`, after
the default pinctrl state can be selected. The electrical state of the clock
pins before that point has not been verified. Check for clock contention during
initial hardware testing, including overlay application and stream startup.

- **Overlays:** `audiox-hat-v1-pi5.dtbo` (`brcm,bcm2712`) and `audiox-hat-v1-pi4.dtbo` (`brcm,bcm2711`)
- **Clocks:** **HAT is I2S clock producer (`ADC1` master mode)** — `Y1` (`24.576 MHz`, schematic label `ECS-2520MV-245.76` / assembled as `C5203564`) feeds `ADC1`–`ADC4` via `U3` (`74LVC244`, `1OE`/`2OE` tied to `GND`) and `R12`/`R13` (`33 Ω`); `ADC1` (`MDO_IN = +3.3VA`) outputs `BCK_RAW`/`LRCK_RAW` through `U3` and `33 Ω` series resistors to `I2S_BCLK` (`R14`, `GPIO 18`), `I2S_LRCLK` (`R17`, `GPIO 19`), `ADC2`–`ADC4` (`R15`/`R18`), and `DAC1`–`DAC4` (`R16`/`R19`). **Pi must run as `i2s_clk_consumer` (`CBP_CFP`)** — do not load `i2s_clk_producer`, or the Pi and `U3` will contend across `33 Ω`.
- **Sample Rate:** Fixed at `48000 Hz` (`24.576 MHz / 512`).
- **Boot-Time Muting:** Clocks run continuously whenever `+3.3VA` is powered. Outputs stay muted at boot solely via the external `10 kΩ` pull-downs (`R52` on `GPIO 13`, `R53` on `GPIO 6`).
- **Detection (v1):** No ID EEPROM. Input-only probing checks the pull-downs on
    `GPIO 6` and `GPIO 13`, the pull-up on `GPIO 16`, and transitions on `GPIO 19`.
  This signature is not unique, so the WebUI asks the user to confirm the board.

## Control & Fan Pins

| GPIO | Phys Pin | Function | External Bias | Pi Boot Default | Runtime Dir | Notes |
| ---: | ---: | :--- | :--- | :--- | :--- | :--- |
| `6` | 31 | `XSMT` (`DAC2`–`DAC4`) | `10 kΩ` pull-down (`R53`) | Pull-up (~50 kΩ) → ~0.55 V (LOW) | Output | Active-high unmute (`0` = muted, `1` = unmuted). Keep `0` on Pi 4. |
| `13` | 33 | `XSMT` (`DAC1`) + `MUTE` (`AMP1` / `MAX97220A`) | `10 kΩ` pull-down (`R52`) | Pull-down → LOW | Output | Single net (`GPIO13/PWM1`) controls both `DAC1` and `AMP1` together (`0` = muted, `1` = enabled). |
| `16` | 36 | Fan Pin 3 (`TACH`) / HAT Detect | `10 kΩ` pull-up to `3.3 V` | Pull-down → ~2.75 V (HIGH) | Input | Sample with `BIAS_PULL_DOWN` for up to ~80 ms in case a spinning fan pulses tach low. The fan driver uses falling edges for RPM after activation. |
| `17` | 11 | Fan Pin 4 (`PWM` via transistor) | — | Pull-down → transistor off | Output / PWM | Inverting low-side stage: `LOW` lets fan PWM float high (~100% speed); `HIGH` pulls PWM low (duty cycle inverted). |

## I2S Audio Bus (`GPIO 18–27`)

`GPIO 18` and `GPIO 19` are **inputs** to the Pi. All pins stay in `INPUT` mode until the consumer-mode overlay loads via `configfs`.

| GPIO | Phys Pin | Signal | Pi Dir | ALSA Ch | Hardware | Pi 4 | Pi 5 |
| ---: | ---: | :--- | :--- | :--- | :--- | :---: | :---: |
| `18` | 12 | `BCLK` | Input | — | Shared (from `ADC1` via `U3` + `R14` `33 Ω`) | Yes | Yes |
| `19` | 35 | `LRCLK` | Input | — | Shared (from `ADC1` via `U3` + `R17` `33 Ω`) | Yes | Yes |
| `20` | 38 | `SDI0` | Input | In `0, 1` | `ADC1` L/R (`PCM1808`, master) | Yes | Yes |
| `21` | 40 | `SDO0` | Output | Out `0, 1` | `DAC1` L/R (`PCM510xA`) → `AMP1` → `J11` | Yes | Yes |
| `22` | 15 | `SDI1` | Input | In `2, 3` | `ADC2` L/R (`PCM1808`, slave) | — | Yes |
| `23` | 16 | `SDO1` | Output | Out `2, 3` | `DAC2` L/R (`PCM510xA`) → `J12` | — | Yes |
| `24` | 18 | `SDI2` | Input | In `4, 5` | `ADC3` L/R (`PCM1808`, slave) | — | Yes |
| `25` | 22 | `SDO2` | Output | Out `4, 5` | `DAC3` L/R (`PCM510xA`) → `J13` | — | Yes |
| `26` | 37 | `SDI3` | Input | In `6, 7` | `ADC4` L/R (`PCM1808`, slave) | — | Yes |
| `27` | 13 | `SDO3` | Output | Out `6, 7` | `DAC4` L/R (`PCM510xA`) | — | Yes |

## Runtime Bring-Up Sequence

1. **Locate GPIO chip:** Open `/dev/gpiochip*` matching label `pinctrl-rp1` (Pi 5) or `pinctrl-bcm2711` (Pi 4).
2. **Detect HAT v1:** Let the pulls on `GPIO 6` and `13` settle before checking them, and sample `GPIO 16` with a pull-down and `GPIO 19` without bias. A matching signature prompts for WebUI confirmation. Repeat the passive probe immediately before first activation. Missing LRCLK is reported, not activated. Recheck from the WebUI to retry a probe or failed activation.
3. **Hold DACs and `AMP1` muted:** Claim `GPIO 13` (`DAC1` + `AMP1`) and `GPIO 6` (`DAC2`–`DAC4`) as outputs set to `0` (`LOW`), keeping the line fd open for the lifetime of AudioX.
4. **Load consumer-mode overlay via `configfs`:** Check `/proc/device-tree/compatible` for `brcm,bcm2712` and write the matching `.dtbo` to `/sys/kernel/config/device-tree/overlays/audiox-hat-v1/dtbo`.
   - **Pi 5:** `audiox-hat-v1-pi5.dtbo` (`i2s_clk_consumer`, 8ch in / 8ch out on `GPIO 18–27`; `simple-audio-card` with codec nodes as bitclock/frame master).
   - **Pi 4:** `audiox-hat-v1-pi4.dtbo` (`i2s_clk_consumer`, 2ch in / 2ch out on `GPIO 18–21`; `simple-audio-card` with codec nodes as bitclock/frame master; split TX/RX links typically enumerate as playback device `0` and capture device `1`).
5. **Confirm external clock lock with silent stream:** Discover playback and capture PCM indices independently, open both at `S32_LE`, `48000 Hz`, with 2 channels on Pi 4 or 8 on Pi 5, and verify that both streams advance without errors or DMA stalls. This does not independently measure the clock frequency.
6. **Unmute:** Drive `GPIO 13` (`DAC1` + `AMP1`) and `GPIO 6` (`DAC2`–`DAC4`) `HIGH` on Pi 5, or **only `GPIO 13` `HIGH`** on Pi 4.
7. **Fan:** Both overlays bind `pwm-gpio` and `pwm-fan` for inverted
   25 kHz PWM on `GPIO 17`, with tachometer feedback on `GPIO 16`. AudioX
   requests full speed by default and applies an optional custom curve live.
   The separate Pi 5 onboard fan connector is unaffected.

## Notes & Reservations

- **Headphone amp (`AMP1` / `MAX97220A`):** Shares `GPIO 13` (`GPIO13/PWM1`) directly with `DAC1` `XSMT`, so `DAC1` and `AMP1` cannot be toggled independently in software on v1. The hardware owner confirmed `HIGH` enables the amplifier; verify `/SHDN` polarity on the assembled board before unmuting.
- **Fan fail-safety:** Before overlay activation, the default GPIO 17 pull-down is intended to request full speed. The HAT fan driver starts at full speed and is configured to request full speed at kernel shutdown. Verify wiring, polarity, and PWM and tach behaviour on the target board.
- **Future v2 EEPROM:** `GPIO 0` (`ID_SD`, pin 27) and `GPIO 1` (`ID_SC`, pin 28) are unallocated on v1 and available for a HAT/HAT+ ID EEPROM on later revisions.
- **Kernel requirements:** `CONFIG_OF_OVERLAY`, `CONFIG_CONFIGFS_FS`, the board's I2S driver, `CONFIG_SND_SIMPLE_CARD`, and the SPDIF TX/RX stub codecs.