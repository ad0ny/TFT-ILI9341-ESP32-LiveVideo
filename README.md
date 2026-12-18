# 30 Second Rundown
Live video output to a ESP32 and ILI9341 TFT screen via Wi-Fi, including real-time data display through terminal execution. Framework created to run on Windows; Linux/Mac OS implementation not tested yet.

# ESP32 Live Video Stream: 1080p Webcam to ILI9341 over Wi-Fi
 
Stream a 1080p USB webcam from a Windows PC to a 320x240 ILI9341 TFT driven by an ESP32 DevKit V1, over Wi-Fi, at roughly 24 fps.
 
The PC captures at 1080p, center-crops to 4:3, downscales to 320x240, JPEG-encodes, and sends the frame as UDP packets. The ESP32 reassembles each frame, decodes it in strips, and pushes the strips to the display over DMA while it decodes the next one.
 
![Working demo](images/demo.jpg)
![Camera](images/camera.jpg)
 
## Why this project exists
 
As a webcam viewer, this is worse than a phone or a browser tab, and that isn't the goal. The webcam is a convenient test source. The reusable part is the **PC-to-microcontroller video pipeline**: a low-latency, loss-tolerant way to put PC-rendered images (dashboards, computer vision output, screen captures) on a cheap, dedicated display. See [Possible implementations](#possible-implementations).
 
## Measured results
 
Measured on the hardware below. Your numbers will vary with your Wi-Fi environment.
 
| Stage | Result |
|---|---|
| Webcam capture (1080p MJPG, MSMF backend) | ~30 fps |
| PC crop + resize + JPEG encode | ~5-10 ms per frame |
| JPEG size at 320x240 | ~5-9 KB (capped at ~10 KB by adaptive quality) |
| SPI fill benchmark (40 MHz) | 32.4 fps (display-side ceiling) |
| ESP32 decode + draw per frame | ~38-42 ms, so about 24 fps maximum |
| Delivered frame rate | ~24 fps in good conditions, dipping into the high teens when packets are lost |
 
## Architecture
 
```
Webcam (USB 3.0, MJPG 1920x1080 @ 30 fps)
   |  OpenCV, Media Foundation (MSMF) backend
   v
Center-crop to 4:3  ->  resize to 320x240 (INTER_AREA)
   v
JPEG encode (adaptive quality, capped ~10 KB)
   v
UDP: 1400-byte chunks + 1 XOR parity packet per frame
   v   Wi-Fi 2.4 GHz
ESP32 core 0: reassemble, repair one lost chunk, keep only the newest frame
   v
ESP32 core 1: JPEG decode in 320x16 strips -> DMA over VSPI @ 40 MHz -> ILI9341
```
 
Design choices:
 
- **JPEG instead of raw RGB565.** A raw frame is 153,600 bytes, which caps Wi-Fi throughput at single-digit fps. A JPEG is under 10 KB.
- **UDP instead of TCP.** A lost packet drops one frame and the next one replaces it, so lag never builds up.
- **Newest frame wins.** The ESP32 never queues frames. Stale frames are discarded.
- **Decode overlapped with SPI.** The next strip is decoded while DMA sends the previous one, which cut frame time from ~69 ms to ~42 ms.
- **Early downscale on the PC.** The ESP32 only ever sees 320x240.
- **XOR parity packet.** One extra packet per frame lets the receiver rebuild a single lost chunk.
 
### Packet format
 
```
[frame_id: uint32 LE][chunk_idx: uint8][chunk_count: uint8][payload]
 
Data packet:   idx < count, payload up to 1400 bytes
Parity packet: idx == count, payload = [total JPEG length: uint16 LE][1400-byte XOR of all chunks]
```
 
## Hardware requirements
 
- Windows PC with a free USB port (USB 3.0 recommended for 1080p)
- 1080p webcam that supports MJPG
- ESP32 DevKit V1 (no PSRAM required)
- ILI9341 320x240 SPI TFT module
- A 2.4 GHz Wi-Fi network (the ESP32 does not support 5 GHz)
 
## Wiring
 
| ILI9341 pin | ESP32 GPIO | Notes |
|---|---|---|
| VCC | 3V3 | |
| GND | GND | |
| SCK / SCL | GPIO 18 | VSPI clock |
| MOSI / SDA | GPIO 23 | VSPI data out |
| MISO | GPIO 19 | VSPI data in |
| CS | GPIO 15 | Strapping pin |
| DC | GPIO 2 | Strapping pin |
| RST / RES | GPIO 4 | |
| BLK | GPIO 27 | Or tie to 3V3 for an always-on backlight |
 
> **Upload tip:** GPIO 2 and GPIO 15 are ESP32 boot strapping pins. If flashing fails with "Wrong boot mode detected", disconnect the DC wire (GPIO 2), flash, then reconnect it.
 
![Wiring diagram](images/WiringDiagram.jpeg)
 
## Software requirements
 
**ESP32 (Arduino IDE)**
 
- Board package: **esp32 by Espressif** (board: *ESP32 Dev Module*)
- Libraries (Library Manager):
  - **LovyanGFX** (lovyan03), 1.1.16 or newer
  - **JPEGDEC** (bitbank2)
 
**PC (Windows)**
 
- Python 3.8+
- `pip install opencv-python numpy`
 
## Setup guide
 
### 1. Flash the ESP32
 
1. Install the board package and both libraries listed above.
2. Open the sketch and set your credentials:
   ```cpp
   const char* WIFI_SSID = "YOUR_SSID";
   const char* WIFI_PASS = "YOUR_PASSWORD";
   ```
   Don't commit real credentials. Keep them in a local file that's listed in `.gitignore`.
3. Select **ESP32 Dev Module**, upload speed 921600, and upload.
4. Open the Serial Monitor at **115200 baud** and note the IP address.
 
If colors are wrong, toggle these in the panel config:
 
```cpp
cfg.rgb_order = true;   // red and blue swapped
cfg.invert    = true;   // colors look like a photo negative
```
 
### 2. Check Wi-Fi and the display
 
Before streaming video, confirm that the display and network work on their own. A fill benchmark should show about 30 fps at 40 MHz SPI, and an RSSI better than about -65 dBm is comfortable. Weak signal shows up directly as dropped frames.
 
### 3. Run the stream
 
Close any other app that uses the webcam, then run:
 
```
python stream.py <ESP32_IP> --fps 24 --gap-us 500
```
 
Replace `<ESP32_IP>` with the address from the Serial Monitor (type the number only, with no angle brackets).
 
| Option | Default | Purpose |
|---|---|---|
| `--fps` | 24 | Send rate. Don't exceed what the ESP32 can display (~24). |
| `--quality` | 65 | Maximum JPEG quality. It's lowered automatically to stay under ~10 KB. |
| `--gap-us` | 500 | Pause between packets of one frame. Larger values reduce bursts. |
| `--cam` | 0 | Camera index. |
 
### 4. Read the ESP32 stats
 
Once per second the ESP32 prints a line like:
 
```
expected  24 | complete  24 | shown  24.0 fps | superseded 0 | decode avg 38.1 ms | bad pkts 0 | decode fails 0 | RSSI -54
```
 
- `expected`: frames the PC sent this second
- `complete`: frames that fully arrived (the gap is Wi-Fi loss)
- `shown`: frames actually displayed
- `superseded`: complete frames replaced before they could be shown
- `decode avg`: decode plus SPI time per frame, which sets the display ceiling
- `exit python code`: Pressing Ctrl+C will cancel the live feed and freeze the screen, shortly after a "No signal" mesage will appear. Both the ESP32 and python script will have to be rebooted.
![No signal](images/noconnection.jpg)
 
## Troubleshooting
 
| Symptom | Likely cause and fix |
|---|---|
| Camera runs at ~2 fps | The DirectShow backend is slow with some cameras. Use `cv2.CAP_MSMF` instead of `cv2.CAP_DSHOW`. |
| `No module named 'cv2'` | `python -m pip install opencv-python numpy` |
| "No replies" / nothing displayed | Allow Python through Windows Firewall (private networks). Check that the PC and ESP32 are on the same subnet. |
| `complete` well below `expected` | Wi-Fi loss. Move the ESP32 closer to the router, set the router's 2.4 GHz channel to 1, 6, or 11 at 20 MHz width, and keep the ESP32 away from USB 3.0 cables. |
| Upload fails with a boot-mode error | Disconnect GPIO 2 while flashing. |
| Screen holds the last frame after the PC stops | Expected. The sketch has no timeout unless you add a "No signal" message. |
 
## Possible implementations
 
The webcam is only one frame source. Most of these need changes on the PC side only, with the ESP32 firmware untouched.
 
- **Desk dashboard:** CPU/GPU stats, build status, weather, calendar, or now-playing, rendered on the PC and sent as images.
- **Screen mirror:** capture a region of the desktop with `mss` and send it to a small always-on display.
- **Computer vision output:** run face detection, object tracking, or QR reading on the full 1080p frame on the PC, draw the result at 320x240, and let the ESP32 act as a tiny smart display.
- **IP camera or RTSP monitor:** replace `VideoCapture(0)` with a stream URL.
- **Multi-display signage:** send the same stream to several ESP32 boards.
- **Other panels:** swap the LovyanGFX panel class (ST7789, ILI9488) and adjust the resize target.
- **Two-way control:** have the ESP32 send button, touch, or sensor data back to the PC over the same socket.
 
## Limitations
 
- **Frame rate ceiling is about 24 fps.** It's set by ESP32 JPEG decode plus SPI transfer at 40 MHz. 80 MHz SPI might raise it, but many ILI9341 modules glitch at that speed, and I haven't verified it here.
- **Resolution is fixed at 320x240.** Higher-resolution panels would reduce the frame rate roughly in proportion to pixel count.
- **Wi-Fi loss costs frames.** UDP does not retransmit. A frame is lost if more than one of its packets is lost, so frame rate dips to the high teens in poor conditions.
- **Parity recovery was not independently measured.** The parity packet is part of the protocol, but I didn't confirm how many frames it repaired.
- **Not a good webcam viewer.** A phone app or browser gives better quality, frame rate, and audio. There is no audio support here.
- **Windows and webcam specifics.** The camera settings (MJPG, MSMF) were tuned for one camera and driver. Other cameras may need different settings.
- **One sender per ESP32.** Two senders at once will interleave frame IDs and corrupt the display.
- **No encryption or authentication.** Anyone on the network can send frames to the ESP32's UDP port. Use it only on a trusted network.
- **No automatic reconnect.** If Wi-Fi drops, the ESP32 restarts only if it fails to connect at boot.
