import argparse, socket, struct, time
import numpy as np
import cv2

CHUNK = 1400
MAX_CHUNKS = 16
W, H = 320, 240

ap = argparse.ArgumentParser()
ap.add_argument("ip", help="ESP32 IP address")
ap.add_argument("--port", type=int, default=5005)
ap.add_argument("--fps", type=float, default=24)
ap.add_argument("--quality", type=int, default=65)
ap.add_argument("--cam", type=int, default=0)
ap.add_argument("--gap-us", type=int, default=500)
args = ap.parse_args()

cap = cv2.VideoCapture(args.cam, cv2.CAP_MSMF)
cap.set(cv2.CAP_PROP_FOURCC, cv2.VideoWriter_fourcc(*"MJPG"))
cap.set(cv2.CAP_PROP_FRAME_WIDTH, 1920)
cap.set(cv2.CAP_PROP_FRAME_HEIGHT, 1080)
cap.set(cv2.CAP_PROP_FPS, 30)
if not cap.isOpened():
    raise SystemExit("Could not open camera.")

w = int(cap.get(cv2.CAP_PROP_FRAME_WIDTH))
h = int(cap.get(cv2.CAP_PROP_FRAME_HEIGHT))
print(f"Camera running at {w}x{h}")
crop_w = h * 4 // 3
x0 = (w - crop_w) // 2

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
dest = (args.ip, args.port)

def spin(seconds):
    end = time.perf_counter() + seconds
    while time.perf_counter() < end:
        pass

MAX_BYTES = 10 * 1024
q = args.quality
period = 1.0 / args.fps
next_t = time.perf_counter()
fid = 0
sent = bytes_sent = too_big = 0
count = 0
t_report = time.perf_counter()

print(f"Streaming (with parity) to {args.ip}:{args.port} at {args.fps} fps. Ctrl+C to stop.")
try:
    while True:
        ok, frame = cap.read()
        if not ok:
            continue
        small = cv2.resize(frame[:, x0:x0 + crop_w], (W, H), interpolation=cv2.INTER_AREA)

        params = [cv2.IMWRITE_JPEG_QUALITY, q, cv2.IMWRITE_JPEG_PROGRESSIVE, 0, cv2.IMWRITE_JPEG_OPTIMIZE, 0]
        ok, jpg = cv2.imencode(".jpg", small, params)
        while len(jpg) > MAX_BYTES and q > 20:
            q -= 5
            params[1] = q
            ok, jpg = cv2.imencode(".jpg", small, params)
        if len(jpg) < MAX_BYTES * 0.85 and q < args.quality:
            q += 1

        data = jpg.tobytes()
        count = (len(data) + CHUNK - 1) // CHUNK
        if count > MAX_CHUNKS - 1:
            too_big += 1
        else:
            fid += 1
            pad = np.frombuffer(data + bytes(count * CHUNK - len(data)), np.uint8).reshape(count, CHUNK)
            par = np.bitwise_xor.reduce(pad, axis=0).tobytes()
            for i in range(count):
                sock.sendto(struct.pack("<IBB", fid, i, count) + data[i * CHUNK:(i + 1) * CHUNK], dest)
                if args.gap_us:
                    spin(args.gap_us / 1e6)
            sock.sendto(struct.pack("<IBBH", fid, count, count, len(data)) + par, dest)
            sent += 1
            bytes_sent += len(data)

        now = time.perf_counter()
        if now - t_report >= 1.0:
            n = max(sent, 1)
            print(f"sent {sent / (now - t_report):5.1f} fps | JPEG {bytes_sent / n / 1024:5.1f} KB "
                  f"({count} chunks + parity) | quality {q}"
                  + (f" | TOO BIG: {too_big}" if too_big else ""))
            sent = bytes_sent = too_big = 0
            t_report = now

        next_t += period
        if next_t < time.perf_counter() - period:
            next_t = time.perf_counter()
        while time.perf_counter() < next_t:
            pass
except KeyboardInterrupt:
    print("\nStopped.")
finally:
    cap.release()