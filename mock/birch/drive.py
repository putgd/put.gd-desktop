#!/usr/bin/python3
"""Uses the lab desktop the way a person at its screen does, over the same shared screen the wall shows.

Runs inside the container. Reads one command per line from standard input:
  move X Y [SECONDS] | click [X Y] | right [X Y] | drag X1 Y1 X2 Y2 | wheel UP_OR_DOWN N
  key ctrl+alt+2 | hold ctrl+alt | release ctrl+alt | type WORDS | wait SECONDS
  shot FILE [X Y W H] | film FILE | cut | run SHELL COMMAND"""
import pathlib
import socket
import struct
import subprocess
import sys
import threading
import time

from PIL import Image

KEYS = {'ctrl': 0xffe3, 'shift': 0xffe1, 'alt': 0xffe9, 'meta': 0xffeb, 'print': 0xff61, 'esc': 0xff1b, 'tab': 0xff09, 'enter': 0xff0d,
        'backspace': 0xff08, 'delete': 0xffff, 'up': 0xff52, 'down': 0xff54, 'left': 0xff51, 'right': 0xff53, 'space': 0x20, 'home': 0xff50,
        'end': 0xff57, 'pagedown': 0xff56, 'pageup': 0xff55, **{f'f{n}': 0xffbd + n for n in range(1, 13)}}


class Screen:
    def __init__(self):
        self.socket = socket.create_connection(('127.0.0.1', 5900), 10)
        self.socket.settimeout(None)
        self.lock = threading.Lock()
        self.read(12)
        self.socket.sendall(b'RFB 003.008\n')
        self.read(self.read(1)[0])
        self.socket.sendall(b'\1')
        assert self.read(4) == b'\0\0\0\0'
        self.socket.sendall(b'\1')
        self.width, self.height = struct.unpack('>HH', self.read(4))
        self.read(16)
        self.read(struct.unpack('>I', self.read(4))[0])
        self.send(struct.pack('>B3xBBBBHHHBBB3x', 0, 32, 24, 0, 1, 255, 255, 255, 0, 8, 16))  # bytes R G B x
        self.send(struct.pack('>BxHi', 2, 1, 0))
        self.image = Image.new('RGB', (self.width, self.height))
        self.x, self.y, self.buttons, self.film, self.frames = self.width // 2, self.height // 2, 0, None, 0
        self.first = threading.Event()
        self.ask(False)
        threading.Thread(target=self.follow, daemon=True).start()
        self.first.wait(10)

    def read(self, size):
        out = bytearray()
        while len(out) < size:
            part = self.socket.recv(size - len(out))
            if not part:
                raise EOFError
            out += part
        return bytes(out)

    def send(self, data):
        with self.lock:
            self.socket.sendall(data)

    def ask(self, incremental=True):
        self.send(struct.pack('>BBHHHH', 3, incremental, 0, 0, self.width, self.height))

    def follow(self):
        while True:
            kind = self.read(1)[0]
            if kind == 0:
                for _ in range(struct.unpack('>xH', self.read(3))[0]):
                    x, y, w, h, _ = struct.unpack('>HHHHi', self.read(12))
                    if w and h:
                        self.image.paste(Image.frombytes('RGB', (w, h), self.read(w * h * 4), 'raw', 'RGBX'), (x, y))
                self.first.set()
                time.sleep(0.02)
                self.ask()
            elif kind == 1:
                self.read(struct.unpack('>xHH', self.read(5))[1] * 6)
            elif kind == 3:
                self.read(struct.unpack('>3xI', self.read(7))[0])

    def point(self, x, y):
        self.x, self.y = int(x), int(y)
        self.send(struct.pack('>BBHH', 5, self.buttons, self.x, self.y))

    def move(self, x, y, seconds=0.35):
        steps = max(1, int(float(seconds) * 50))
        from_x, from_y = self.x, self.y
        for step in range(1, steps + 1):
            t = step / steps
            t = t * t * (3 - 2 * t)
            self.point(from_x + (float(x) - from_x) * t, from_y + (float(y) - from_y) * t)
            time.sleep(0.02)

    def button(self, mask, down):
        self.buttons = self.buttons | mask if down else self.buttons & ~mask
        self.point(self.x, self.y)
        time.sleep(0.06)

    def press(self, mask=1):
        self.button(mask, True)
        self.button(mask, False)

    def keys(self, chord, down):
        names = chord.split('+')
        for name in names if down else reversed(names):
            code = KEYS.get(name) or ord(name)
            self.send(struct.pack('>BBxxI', 4, down, code))
            time.sleep(0.05)

    def record(self, path):
        self.film = subprocess.Popen(['ffmpeg', '-y', '-loglevel', 'error', '-f', 'rawvideo', '-pix_fmt', 'rgb24', '-s', f'{self.width}x{self.height}',
                                      '-r', '20', '-i', '-', '-c:v', 'libx264', '-crf', '20', '-pix_fmt', 'yuv420p', path], stdin=subprocess.PIPE)
        pen = self.pointer()

        def frames(film=self.film):
            at = time.monotonic()
            while self.film is film:
                image = self.image.copy()
                image.paste(pen, (self.x, self.y), pen)
                film.stdin.write(image.tobytes())
                at += 0.05
                time.sleep(max(0, at - time.monotonic()))
        self.thread = threading.Thread(target=frames, daemon=True)
        self.thread.start()

    @staticmethod
    def pointer():
        from PIL import ImageDraw
        big = Image.new('RGBA', (96, 120))
        ImageDraw.Draw(big).polygon([(8, 4), (8, 84), (28, 66), (42, 98), (56, 92), (42, 60), (70, 60)], fill='white', outline='black', width=5)
        return big.resize((24, 30), Image.LANCZOS)

    def cut(self):
        film, self.film = self.film, None
        self.thread.join()
        film.stdin.close()
        film.wait()


def main():
    screen = Screen()
    for line in sys.stdin:
        words = line.split()
        if not words or words[0].startswith('#'):
            continue
        name, rest = words[0], words[1:]
        if name == 'move':
            screen.move(*rest)
        elif name in ('click', 'right'):
            if rest:
                screen.move(*rest[:2])
            time.sleep(0.08)
            screen.press(1 if name == 'click' else 4)
        elif name == 'drag':
            screen.move(*rest[:2])
            screen.button(1, True)
            screen.move(*rest[2:4], 0.8)
            time.sleep(0.1)
            screen.button(1, False)
        elif name == 'wheel':
            for _ in range(int(rest[1])):
                screen.press(8 if rest[0] == 'up' else 16)
        elif name == 'key':
            screen.keys(rest[0], True)
            time.sleep(0.08)
            screen.keys(rest[0], False)
        elif name in ('hold', 'release'):
            screen.keys(rest[0], name == 'hold')
        elif name == 'type':
            for letter in line.strip()[5:]:
                screen.keys('space' if letter == ' ' else letter, True)
                screen.keys('space' if letter == ' ' else letter, False)
        elif name == 'wait':
            time.sleep(float(rest[0]))
        elif name == 'shot':
            time.sleep(0.25)
            image = screen.image.copy()
            if len(rest) == 5:
                x, y, w, h = map(int, rest[1:])
                image = image.crop((x, y, x + w, y + h))
            pathlib.Path(rest[0]).parent.mkdir(parents=True, exist_ok=True)
            image.save(rest[0])
        elif name == 'film':
            screen.record(rest[0])
        elif name == 'cut':
            screen.cut()
        elif name == 'run':
            done = subprocess.run(line.strip()[4:], shell=True, capture_output=True, text=True)
            print(done.stdout + done.stderr, flush=True)
        else:
            sys.exit(f'unknown command: {line}')


main()
