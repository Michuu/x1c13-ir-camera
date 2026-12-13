"""IR camera and IR light of the ThinkPad X1 Carbon Gen 13, for tools and Howdy's "x1c13" recording
plugin (howdy/x1c13_reader.py). Needs the drivers from this repository, media-ctl (v4l-utils) in
PATH, numpy, and read/write access to /dev/video*, /dev/media*, /dev/v4l-subdev* and the camera's
I2C bus (/dev/i2c-*, i2c-dev loaded) -- root, or the video group plus udev rules.

Media graph (pkgs/ir-camera): ov08x40 -> "Intel CVS":0, vd55g -> "Intel CVS":2,
"Intel CVS":1 -> "Intel IPU6 CSI2 0" -> "Intel IPU6 ISYS Capture 0". The CVS forwards one
sensor at a time; its enabled input link selects which (video-mux rules: the active input must
be disabled before another is enabled, and nothing switches while a stream runs). IRStream
selects the IR input, streams Y10 644x604 and selects the colour input again when it stops.

IR light: TI LM3643 (ACPI INT347D, I2C 0x63) on the camera's usbio I2C bus, torch mode.
"""

import fcntl, glob, mmap, os, select, struct, subprocess

import numpy as np

MEDIA_CTL = "media-ctl"  # packagers may substitute an absolute path

CVS = "Intel CVS"
CSI = "Intel IPU6 CSI2 0"
CAPTURE = "Intel IPU6 ISYS Capture 0"
RGB_IN, IR_IN = 0, 2


class IRLight:
    ADDR, EN, T1, T2, ID = 0x63, 0x01, 0x05, 0x06, 0x0C

    def __init__(self):
        path = os.path.realpath("/sys/bus/i2c/devices/i2c-INT347D:00")
        bus = next(
            p
            for p in path.split("/")
            if p.startswith("i2c-") and p[4:].isdigit()
        )
        self.fd = os.open("/dev/" + bus, os.O_RDWR)
        fcntl.ioctl(self.fd, 0x0703, self.ADDR)  # I2C_SLAVE
        if self.read(self.ID) != 0x02:
            os.close(self.fd)
            raise OSError(0, "LM3643 not found")

    def read(self, reg):
        os.write(self.fd, bytes([reg]))
        return os.read(self.fd, 1)[0]

    def set(self, on, code=0x3F):
        if on:
            os.write(self.fd, bytes([self.T1, 0x80 | min(code, 0x3F)]))
            os.write(self.fd, bytes([self.T2, 0x80 | min(code, 0x3F)]))
            os.write(
                self.fd, bytes([self.EN, 0x8B])
            )  # TX pin, torch mode, both LEDs
        else:
            os.write(self.fd, bytes([self.EN, 0x80]))

    def close(self):
        try:
            self.set(False)
        finally:
            os.close(self.fd)


def subdev(prefix):
    for f in glob.glob("/sys/class/video4linux/v4l-subdev*/name"):
        n = open(f).read().strip()
        if n.startswith(prefix):
            return n
    return None


def subdev_node(prefix):
    for f in glob.glob("/sys/class/video4linux/v4l-subdev*/name"):
        if open(f).read().strip().startswith(prefix):
            return "/dev/" + f.split("/")[-2]
    return None


V4L2_CID_EXPOSURE_AUTO = 0x009A0901  # menu: 0 = auto, 1 = manual
V4L2_CID_AUTO_EXPOSURE_BIAS = (
    0x009A0913  # int menu index 0..12, VD55G0 default 6
)


def set_ctrl(node, cid, value):
    fd = os.open(node, os.O_RDWR)
    try:
        fcntl.ioctl(
            fd, _iowr(28, 8), struct.pack("Ii", cid, value)
        )  # VIDIOC_S_CTRL
    finally:
        os.close(fd)


def capture_nodes():
    """(/dev/videoN, /dev/mediaN) of the IPU capture device the CVS feeds."""
    for d in glob.glob("/sys/class/video4linux/video*"):
        if open(d + "/name").read().strip() == CAPTURE:
            media = [
                m for m in os.listdir(d + "/device") if m.startswith("media")
            ]
            if media:
                return "/dev/" + os.path.basename(d), "/dev/" + media[0]
    raise OSError(
        0, "no IPU6 capture device (needs the ir-camera kernel modules)"
    )


def _iowr(nr, size):
    return (3 << 30) | (size << 16) | (ord("V") << 8) | nr


def _iow(nr, size):
    return (1 << 30) | (size << 16) | (ord("V") << 8) | nr


def _vbuf(index=0):
    b = bytearray(88)
    struct.pack_into(
        "III", b, 0, index, 1, 0
    )  # index, type VIDEO_CAPTURE, bytesused
    struct.pack_into("I", b, 60, 1)  # memory MMAP
    return b


def to8(a, lo_pct=1, hi_pct=99.5):
    """10-bit frame to 8 bit, stretched between two percentiles."""
    lo, hi = np.percentile(a, (lo_pct, hi_pct))
    return np.clip(
        (a.astype(np.float32) - lo) * (255.0 / max(1.0, hi - lo)), 0, 255
    ).astype(np.uint8)


class IRStream:
    W, H = 644, 604

    def __init__(self):
        self.video, self.media = capture_nodes()
        self.ir, self.rgb = subdev("vd55g"), subdev("ov08x40")
        if not self.ir:
            raise OSError(
                0, "no IR sensor (needs the ir-camera kernel modules)"
            )
        self.fd, self.maps = None, []

    def _mc(self, *args):
        r = subprocess.run(
            [MEDIA_CTL, "-d", self.media, *args],
            capture_output=True,
            text=True,
        )
        if r.returncode:
            raise OSError(
                0,
                "media-ctl %s: %s"
                % (args[0], (r.stderr or r.stdout).strip()[:200]),
            )

    def _link(self, sensor, pad, on):
        self._mc("-l", '"%s":0 -> "%s":%d [%d]' % (sensor, CVS, pad, on))

    def select_ir(self):
        fmt = "Y10_1X10/%dx%d" % (self.W, self.H)
        if self.rgb:
            self._link(
                self.rgb, RGB_IN, 0
            )  # fails (busy) while the colour camera streams
        self._link(self.ir, IR_IN, 1)
        self._mc("-V", '"%s":0 [fmt:%s]' % (self.ir, fmt))
        self._mc("-V", '"%s":%d [fmt:%s]' % (CVS, IR_IN, fmt))
        self._mc("-V", '"%s":0 [fmt:%s]' % (CSI, fmt))
        self._mc("-V", '"%s":1 [fmt:%s]' % (CSI, fmt))
        self._mc("-l", '"%s":1 -> "%s":0 [1]' % (CSI, CAPTURE))

    def select_rgb(self):
        self._link(self.ir, IR_IN, 0)
        if self.rgb:
            self._link(self.rgb, RGB_IN, 1)

    # The sensor's auto-exposure meters the whole frame: with the IR light on, a face close to
    # the screen and a dark room behind it, the default target (bias 6) clips the face to
    # white and face detection fails. Bias 3 clipped 0.1 %, 2 leaves margin (2026-12-13).
    AE_BIAS = 2

    def exposure_for_faces(self):
        node = subdev_node("vd55g")
        if node:
            # manual mode locks the bias control, so switch to auto first
            set_ctrl(node, V4L2_CID_EXPOSURE_AUTO, 0)
            set_ctrl(node, V4L2_CID_AUTO_EXPOSURE_BIAS, self.AE_BIAS)

    def start(self, nbufs=4):
        self.exposure_for_faces()
        self.select_ir()
        try:
            self.fd = os.open(self.video, os.O_RDWR | os.O_NONBLOCK)
            fmt = bytearray(208)
            struct.pack_into(
                "IIIII", fmt, 0, 1, 0, self.W, self.H, 0x20303159
            )  # 'Y10 '
            struct.pack_into("I", fmt, 20, 1)  # field NONE
            fcntl.ioctl(self.fd, _iowr(5, 208), fmt)  # VIDIOC_S_FMT
            self.w, self.h, _pix, _f, self.stride = struct.unpack_from(
                "IIIII", fmt, 8
            )
            req = bytearray(struct.pack("IIIIB3x", nbufs, 1, 1, 0, 0))
            fcntl.ioctl(self.fd, _iowr(8, 20), req)  # VIDIOC_REQBUFS
            for i in range(struct.unpack_from("I", req, 0)[0]):
                b = _vbuf(i)
                fcntl.ioctl(self.fd, _iowr(9, 88), b)  # VIDIOC_QUERYBUF
                off, length = (
                    struct.unpack_from("I", b, 64)[0],
                    struct.unpack_from("I", b, 72)[0],
                )
                self.maps.append(
                    mmap.mmap(
                        self.fd,
                        length,
                        mmap.MAP_SHARED,
                        mmap.PROT_READ | mmap.PROT_WRITE,
                        offset=off,
                    )
                )
                fcntl.ioctl(self.fd, _iowr(15, 88), _vbuf(i))  # VIDIOC_QBUF
            fcntl.ioctl(
                self.fd, _iow(18, 4), struct.pack("I", 1)
            )  # VIDIOC_STREAMON
        except BaseException:
            self.stop()
            raise
        return self

    def read(self, timeout=1.0):
        """Next frame as a uint16 (h, w) array, or None on timeout."""
        if not select.select([self.fd], [], [], timeout)[0]:
            return None
        b = _vbuf()
        try:
            fcntl.ioctl(self.fd, _iowr(17, 88), b)  # VIDIOC_DQBUF
        except BlockingIOError:
            return None
        idx = struct.unpack_from("I", b, 0)[0]
        a = (
            np.frombuffer(self.maps[idx][: self.stride * self.h], dtype="<u2")
            .reshape(self.h, self.stride // 2)[:, : self.w]
            .copy()
        )
        fcntl.ioctl(self.fd, _iowr(15, 88), _vbuf(idx))
        return a

    def stop(self):
        if self.fd is not None:
            try:
                fcntl.ioctl(
                    self.fd, _iow(19, 4), struct.pack("I", 1)
                )  # VIDIOC_STREAMOFF
            except OSError:
                pass
            for m in self.maps:
                m.close()
            self.maps = []
            os.close(self.fd)
            self.fd = None
        try:
            self.select_rgb()
        except OSError:
            pass

    def __enter__(self):
        return self.start()

    def __exit__(self, *exc):
        self.stop()
