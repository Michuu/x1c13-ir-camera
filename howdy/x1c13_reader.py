# Howdy recording plugin "x1c13": the IR camera of the ThinkPad X1 Carbon Gen 13.
#
# The IR sensor sits behind the Intel CVS bridge (drivers/ in this repo), so it is not a plain V4L2
# webcam: the bridge input has to be switched to IR first, and the frames are 10-bit grey.
# x1c13_ir (tools/x1c13_ir.py) does that; this reader adds the IR light and gives Howdy
# 8-bit BGR frames in the cv2.VideoCapture interface it expects. device_path is not used for
# capture (Howdy only checks it exists).
#
# If the colour camera is streaming (a video call), the bridge can't switch and opening fails;
# Howdy then exits with an error and PAM falls back to the next method.

import os
import sys

import cv2

# where tools/x1c13_ir.py is installed (make install-tools; the Nix package substitutes it)
sys.path.insert(0, os.environ.get("X1C13_IR_LIB", "/usr/local/lib/x1c13-ir-camera"))
from x1c13_ir import IRLight, IRStream, to8  # noqa: E402


class x1c13_reader:
    def __init__(self, device_path, device_format):
        self.light = None
        self.cam = IRStream()
        try:
            self.light = IRLight()
            self.light.set(True)
        except OSError:
            self.light = None  # still works in daylight, only worse
        try:
            self.cam.start()
        except BaseException:
            self.release()
            raise

    def set(self, prop, setting):
        pass  # fixed mode; exposure is handled by stretching each frame

    def get(self, prop):
        if prop == cv2.CAP_PROP_FRAME_WIDTH:
            return self.cam.W
        if prop == cv2.CAP_PROP_FRAME_HEIGHT:
            return self.cam.H
        return 0

    def grab(self):
        self.cam.read()

    def read(self):
        a = self.cam.read()
        if a is None:
            return False, None
        return True, cv2.cvtColor(to8(a), cv2.COLOR_GRAY2BGR)

    def release(self):
        if self.cam is not None:
            self.cam.stop()
            self.cam = None
        if self.light is not None:
            self.light.close()
            self.light = None
