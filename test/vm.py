"""Drive PartMgr.efi in QEMU/OVMF over the serial console and read the screen with pyte."""
import os, time, pexpect, pyte

HERE = os.path.dirname(os.path.abspath(__file__))
MON = '/tmp/partmgr-qmon.sock'
QMP = '/tmp/partmgr-qmp.sock'
UP, DOWN, RIGHT, LEFT, ESC, ENTER, TAB = '\x1b[A', '\x1b[B', '\x1b[C', '\x1b[D', '\x1b', '\r', '\t'


class VM:
    def __init__(self, extra_disks=True, cols=160, rows=50, extra=(), kvm=True):
        os.chdir(HERE)
        code = next(p for p in ('/usr/share/OVMF/OVMF_CODE_4M.fd', '/usr/share/OVMF/OVMF_CODE.fd',
                                '/usr/share/edk2/x64/OVMF_CODE.4m.fd', '/usr/share/edk2-ovmf/x64/OVMF_CODE.fd') if os.path.exists(p))
        args = ['-machine', 'q35', '-m', '512', '-display', 'none', '-serial', 'stdio', '-net', 'none',
                '-drive', 'if=pflash,format=raw,readonly=on,file=' + code,
                '-drive', 'if=pflash,format=raw,file=vars.fd',
                '-drive', 'if=none,id=boot,format=raw,file=boot.img', '-device', 'virtio-blk-pci,drive=boot,bootindex=0']
        if extra_disks:
            args += ['-drive', 'if=none,id=data,format=raw,file=data.img', '-device', 'ide-hd,drive=data,bus=ide.0,model=TestSSD 2TB',
                     '-drive', 'if=none,id=mbr,format=raw,file=mbr.img', '-device', 'virtio-blk-pci,drive=mbr',
                     '-device', 'qemu-xhci', '-drive', 'if=none,id=blank,format=raw,file=blank.img',
                     '-device', 'usb-storage,drive=blank']
        args += list(extra)
        if kvm and os.path.exists('/dev/kvm') and os.access('/dev/kvm', os.W_OK): args += ['-enable-kvm']
        self.p = pexpect.spawn('qemu-system-x86_64', args, encoding='latin-1', timeout=120)
        self.scr = pyte.Screen(cols, rows); self.st = pyte.Stream(self.scr)

    def pump(self, quiet=1.0, maxwait=60):
        end = time.time() + maxwait; last = time.time()
        while time.time() < end:
            try:
                data = self.p.read_nonblocking(65536, timeout=0.2)
                self.st.feed(data); last = time.time()
            except pexpect.TIMEOUT:
                if time.time() - last > quiet: return
            except pexpect.EOF:
                return

    def text(self):
        return '\n'.join(self.scr.display)

    def wait_for(self, s, maxwait=120):
        end = time.time() + maxwait
        while time.time() < end:
            self.pump(quiet=0.5, maxwait=2)
            if s in self.text(): return True
        raise RuntimeError('timeout waiting for %r\n%s' % (s, self.text()))

    def keys(self, *ks, quiet=0.8):
        for k in ks:
            if k == ESC:
                self.p.send('\x1b'); time.sleep(0.6)   # lone ESC: let the terminal driver time out
            else:
                self.p.send(k); time.sleep(0.15)
            self.pump(quiet=0.4, maxwait=10)
        self.pump(quiet=quiet)

    def typ(self, s):
        for c in s:
            self.p.send(c); time.sleep(0.05)
        self.pump(quiet=0.4)

    def show(self, title=''):
        print('=' * 30, title); print(self.text()); print()

    def close(self):
        self.p.terminate(force=True)

    def shot(self, path):
        import socket
        s = socket.socket(socket.AF_UNIX); s.connect(MON); s.recv(4096)
        s.send(('screendump %s -f png\n' % os.path.abspath(path)).encode()); time.sleep(1.5); s.close()

    def qmp(self, cmd, args=None):
        import socket, json
        s = socket.socket(socket.AF_UNIX); s.connect(QMP); s.recv(65536)
        s.send(json.dumps({'execute': 'qmp_capabilities'}).encode()); s.recv(65536)
        s.send(json.dumps({'execute': cmd, 'arguments': args or {}}).encode()); time.sleep(0.2); s.recv(65536); s.close()

    def click(self, x, y, w=1280, h=800):
        ev = lambda *e: self.qmp('input-send-event', {'events': list(e)})
        ev({'type': 'abs', 'data': {'axis': 'x', 'value': x * 32767 // (w - 1)}}, {'type': 'abs', 'data': {'axis': 'y', 'value': y * 32767 // (h - 1)}})
        time.sleep(0.5)
        ev({'type': 'btn', 'data': {'down': True, 'button': 'left'}}); time.sleep(0.3)
        ev({'type': 'btn', 'data': {'down': False, 'button': 'left'}}); time.sleep(1.5)
