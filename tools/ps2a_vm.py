"""PS2A (CMVS) script VM prototype / tracer.

Reference semantics ported from cmvs-rs (vm/bytecode.rs, vm/evaluate.rs, vm/machine.rs).
Usage:
  python ps2a_vm.py <script.ps3> [--trace=N] [--max-steps=N] [--entry=HEX] [--script-dir=DIR]
"""
import sys, struct, math, os

SCRIPT_DIR = 'G:/VGEmu/out/unpacked/script'


class VMError(Exception):
    pass


class Script:
    def __init__(self, raw):
        assert raw[:4] in (b'PS2A', b'PSS0'), 'bad magic %r' % raw[:4]
        (self.hdr_size, self.version_raw, self.key, self.label_count,
         self.code_size, self.data_size, self.text_size, self.entry_pc,
         self.compressed_size, self.decoded_size, self.reserved) = struct.unpack_from('<11I', raw, 4)
        p = 0x30
        self.labels = list(struct.unpack_from('<%dI' % self.label_count, raw, p)); p += 4 * self.label_count
        self.code = raw[p:p + self.code_size]; p += self.code_size
        self.data = bytearray(raw[p:p + self.data_size]); p += self.data_size
        self.text = raw[p:p + self.text_size]

    def cstring_text(self, off):
        if off >= len(self.text):
            raise VMError('text string offset out of range %#x' % off)
        e = self.text.find(b'\0', off)
        if e < 0:
            raise VMError('unterminated text string at %#x' % off)
        return self.text[off:e]

    def cstring_data(self, off):
        e = self.data.find(b'\0', off)
        if e < 0:
            raise VMError('unterminated data string at %#x' % off)
        return bytes(self.data[off:e])


class Decoder:
    def __init__(self, code):
        self.code = code

    def word(self, pos):
        if pos + 2 > len(self.code):
            raise VMError('truncated word at %#x' % pos)
        return struct.unpack_from('<H', self.code, pos)[0]

    def dword(self, pos):
        if pos + 4 > len(self.code):
            raise VMError('truncated dword at %#x' % pos)
        return struct.unpack_from('<I', self.code, pos)[0]

    def expr(self, pos, depth=0):
        if depth >= 64:
            raise VMError('expr depth at %#x' % pos)
        pc = pos
        kind = self.word(pos); pos += 2
        if kind < 0x200 or kind > 0x202:
            raise VMError('expected expr prefix at %#x got %#x' % (pc, kind))
        terms = []
        while True:
            at = pos
            tag = self.word(pos); pos += 2
            if tag == 0x20f:
                return {'pc': pc, 'kind': kind, 'end': pos, 'terms': terms}, pos
            if len(terms) >= 128:
                raise VMError('expr term limit at %#x' % at)
            if tag == 0x200 and kind != 0x201:
                e, pos = self.expr(at, depth + 1)
                terms.append(('nested', tag, e))
            elif tag in (0x101, 0x102, 0x12b) and kind != 0x201:
                e, pos = self.expr(pos, depth + 1)
                terms.append(('nested', tag, e))
            elif tag == 0x121 and kind == 0x201:
                e, pos = self.expr(pos, depth + 1)
                terms.append(('nested', tag, e))
            elif tag in (0x105, 0x109, 0x110, 0x112, 0x12d, 0x12f) and kind != 0x201:
                base = self.dword(pos); pos += 4
                e, pos = self.expr(pos, depth + 1)
                terms.append(('indexed', tag, base, 4, [e]))
            elif tag in (0x107, 0x10b, 0x111, 0x113) and kind != 0x201:
                base = self.dword(pos); pos += 4
                stride = self.word(pos); pos += 2
                e1, pos = self.expr(pos, depth + 1)
                idx = [e1]
                if tag in (0x111, 0x113):
                    e2, pos = self.expr(pos, depth + 1)
                    idx.append(e2)
                terms.append(('indexed', tag, base, stride, idx))
            elif 0x160 <= tag <= 0x17e and (kind != 0x201 or tag <= 0x172):
                terms.append(('op', tag))
            elif tag in (0x120, 0x122, 0x125, 0x127) and kind == 0x201:
                raw = self.dword(pos); pos += 4
                terms.append(('scalar', tag, raw))
            elif tag in (0x100, 0x103, 0x104, 0x106, 0x108, 0x10a, 0x10e, 0x10f,
                         0x129, 0x12a, 0x12c, 0x12e) and kind != 0x201:
                raw = self.dword(pos); pos += 4
                terms.append(('scalar', tag, raw))
            else:
                raise VMError('unsupported expr token %#x at %#x (kind %#x)' % (tag, at, kind))

    def decode(self, pc):
        op = self.word(pc)
        pos = pc + 2
        if 0x200 <= op <= 0x202:
            e, end = self.expr(pc, 0)
            return ('expr', op, e, end)
        if op == 0x400:
            return ('jump', op, self.dword(pos), pos + 4)
        if op in (0x401, 0x402):
            return ('cjump', op, self.dword(pos), pos + 4)
        if op == 0x403:
            return ('cmpjump', op, self.dword(pos), self.dword(pos + 4), pos + 8)
        if op == 0x407:
            return ('longjump', op, self.dword(pos), self.dword(pos + 4), pos + 8)
        if op in (0x405, 0x410):
            return ('label', op, self.word(pos), pos + 2)
        if op in (0x411, 0x412, 0x413):
            return ('stackadj', op, self.word(pos), pos + 2)
        if op == 0x414:
            return ('sret', op, self.word(pos), pos + 2)
        if op in (0x416, 0x430):
            return ('simple', op, pos)
        if op in (0x440, 0x442):
            return ('stackimm', op, self.word(pos), self.dword(pos + 2), pos + 6)
        if 0x2000 <= op <= 0x27ff:
            return ('system', op, op & 0x7ff, pos)
        raise VMError('unsupported instruction %#x at %#x' % (op, pc))


def s32(v):
    v &= 0xffffffff
    return v - 0x100000000 if v & 0x80000000 else v

def u32(v):
    return v & 0xffffffff

def f32(v):
    return struct.unpack('<f', struct.pack('<f', v))[0]

def f32_bits(v):
    return struct.unpack('<I', struct.pack('<f', v))[0]

def bits_f32(b):
    return struct.unpack('<f', struct.pack('<I', b & 0xffffffff))[0]

def trunc_i32(v):
    if math.isnan(v) or v < -2147483648.0 or v >= 2147483648.0:
        return -2147483648
    return int(v)

def binary_int(op, l, r):
    l = s32(l); r = s32(r)
    if op == 0x160: return s32(l * r)
    if op == 0x161:
        if r == 0: raise VMError('int division by zero')
        q = abs(l) // abs(r)
        if (l < 0) != (r < 0): q = -q
        return s32(q)
    if op == 0x162:
        if r == 0: raise VMError('int rem by zero')
        q = abs(l) // abs(r)
        if (l < 0) != (r < 0): q = -q
        return s32(l - q * r)
    if op == 0x163: return s32(l + r)
    if op == 0x164: return s32(l - r)
    if op == 0x165: return s32(l & r)
    if op == 0x166: return s32(l | r)
    if op == 0x167: return s32(l ^ r)
    if op == 0x168: return s32(l << (r & 31))
    if op == 0x169: return s32(l >> (r & 31))
    if op == 0x16a: return int(l > r)
    if op == 0x16b: return int(l >= r)
    if op == 0x16c: return int(l < r)
    if op == 0x16d: return int(l <= r)
    if op == 0x16e: return int(l != 0 and r != 0)
    if op == 0x16f: return int(l != 0 or r != 0)
    if op == 0x171: return int(l == r)
    if op == 0x172: return int(l != r)
    raise VMError('bad int op %#x' % op)

def binary_float(op, l, r):
    l = f32(l); r = f32(r)
    if op == 0x160: return f32(l * r)
    if op == 0x161: return f32(l / r) if r != 0 else float('nan')
    if op == 0x163: return f32(l + r)
    if op == 0x164: return f32(l - r)
    if op == 0x162 or 0x165 <= op <= 0x169:
        return f32(binary_int(op, trunc_i32(l), trunc_i32(r)))
    if op == 0x16a: return float(l > r)
    if op == 0x16b: return float(l >= r)
    if op == 0x16c: return float(l < r)
    if op == 0x16d: return float(l <= r)
    if op == 0x16e: return float(l != 0.0 and r != 0.0)
    if op == 0x16f: return float(l != 0.0 or r != 0.0)
    if op == 0x171: return float(l == r)
    if op == 0x172: return float(l != r)
    raise VMError('bad float op %#x' % op)

COMPOUND = {0x175: 0x163, 0x176: 0x164, 0x177: 0x160, 0x178: 0x161,
            0x179: 0x165, 0x17a: 0x166, 0x17b: 0x162, 0x17c: 0x167,
            0x17d: 0x168, 0x17e: 0x169}


class Image:
    def __init__(self, name, script):
        self.name = name
        self.sc = script
        self.dec = Decoder(script.code)
        self.data = bytearray(script.data)
        self.insns = []
        self.pcs = []
        self.index = {}
        self.targets = set()
        self._decode_layout()

    def _decode_layout(self):
        pc = 0
        code = self.sc.code
        while pc < len(code):
            ins = self.dec.decode(pc)
            self.index[pc] = len(self.insns)
            self.insns.append(ins)
            self.pcs.append(pc)
            pc = ins[-1]
        for ins in self.insns:
            k = ins[0]
            if k in ('jump', 'cjump'):
                self.targets.add(ins[2])
            elif k in ('cmpjump', 'longjump'):
                self.targets.add(ins[3])
        self.targets.update(self.sc.labels)


class VM:
    def __init__(self, script, entry=None, log=None, script_dir=SCRIPT_DIR):
        self.script_dir = script_dir
        self.images = [Image('entry.ps3', script), None, None, None]
        self.slot = 0
        self.pc = script.entry_pc if entry is None else entry
        self.integers = {}
        self.bits = {}
        self.floats = {}
        self.strings = [b''] * 128
        self.sys_int = [0] * 7
        self.sys_float = [0] * 4
        self.result = 0
        self.condition = False
        self.string_buffer = b''
        self.stack = bytearray()
        self.frames = []
        self.cross_calls = []
        self.log = log or (lambda *a: None)
        self.repeat_count = 0
        self.loaded = {}
        self.now_ms = 0
        self.timers = [0] * 10
        self.rng_state = 12345
        self.handlers = {}
        self.handlers[0x81] = VM.h_enter_common
        self.handlers[0x80] = VM.h_replace_main
        self.handlers[0x0b] = VM.h_reset_timer
        self.handlers[0x0c] = VM.h_query_timer
        self.handlers[0x0d] = VM.h_query_timer
        self.handlers[0x0e] = VM.h_mark_time
        self.handlers[0x0f] = VM.h_elapsed_time
        self.handlers[0x07] = VM.h_clock_s
        self.handlers[0x08] = VM.h_clock_ms
        self.handlers[0x09] = VM.h_clock_delta
        self.handlers[0xd4] = VM.h_rand
        self.handlers[0x88] = VM.h_register_callback
        self.handlers[0x8a] = VM.h_call_callback
        self.handlers[0x8b] = VM.h_disable_callback
        self.handlers[0x89] = VM.h_auto_callbacks
        self.handlers[0x42a] = VM.h_arm_callback
        self.callbacks = {}
        self.callbacks_enabled = False
        self.objects = {}
        self.image_index = None
        self.image_meta = {}
        for c in (0x20, 0x21, 0x22, 0x23, 0x25, 0x26, 0x27, 0x28, 0x2d, 0x2e, 0x2f,
                  0x30, 0x33, 0x34, 0x35, 0x38, 0x3b, 0x3f,
                  0x40, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b, 0x4c,
                  0x50, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x321, 0x322):
            self.handlers[c] = VM.h_scene
        self.handlers[0x2ef] = VM.h_query_skipping
        self.handlers[0x152] = VM.h_append_text
        self.handlers[0x153] = VM.h_wait
        self.handlers[0x158] = VM.h_wait
        self.handlers[0x281] = VM.h_seq_index
        self.handlers[0x1ee] = VM.h_done_track
        self.handlers[0x1fd] = VM.h_done_track
        self.handlers[0x1e2] = VM.h_done_track
        self.handlers[0x1e7] = VM.h_done_track
        self.handlers[0x1ec] = VM.h_noop
        self.handlers[0x1ed] = VM.h_noop
        self.handlers[0x1fc] = VM.h_noop
        self.handlers[0x2c6] = VM.h_zero_result
        self.handlers[0x2c5] = VM.h_noop
        self.handlers[0x31a] = VM.h_zero_result
        self.handlers[0x14b] = VM.h_zero_result
        self.handlers[0x17b] = VM.h_zero_result
        self.handlers[0x15e] = VM.h_zero_result
        self.input_released = {}
        self.input_held = {}
        self.text_log = []
        for c in (0x19c, 0x19e, 0x1a0, 0x1a2, 0x1a4, 0x1a6, 0x1a8, 0x1aa, 0x1ac,
                  0x1ae, 0x1b0, 0x1b2, 0x1b4, 0x1b6, 0x1b8, 0x1ba, 0x1bc,
                  0x344, 0x346, 0x34a):
            self.handlers[c] = VM.h_input_query
        for c in (0x19d, 0x19f, 0x1a1, 0x1a3, 0x1a5, 0x1a7, 0x1a9, 0x1ab, 0x1ad,
                  0x1af, 0x1b1, 0x1b3, 0x1b5, 0x1b7, 0x1b9, 0x1bb, 0x1bd,
                  0x345, 0x347, 0x34b):
            self.handlers[c] = VM.h_input_consume
        self.input_polls = 0

    @property
    def img(self):
        return self.images[self.slot]

    @property
    def sc(self):
        return self.images[self.slot].sc

    # ---- stack ----
    def push_u32(self, v):
        self.stack += struct.pack('<I', u32(v))

    def reserve(self, raw, count):
        b = struct.pack('<I', u32(raw))
        if count <= 4:
            self.stack += b[:count]
        else:
            self.stack += b + b'\0' * (count - 4)

    def peek_u32(self, dist):
        if len(self.stack) < dist:
            raise VMError('stack underflow (peek %d of %d)' % (dist, len(self.stack)))
        return struct.unpack_from('<I', self.stack, len(self.stack) - dist)[0]

    def read_at(self, off):
        if off < 0 or off + 4 > len(self.stack):
            raise VMError('stack read outside live bytes at %d (sp=%d)' % (off, len(self.stack)))
        return struct.unpack_from('<I', self.stack, off)[0]

    def write_at(self, off, v):
        if off < 0 or off + 4 > len(self.stack):
            raise VMError('stack write outside live bytes at %d (sp=%d)' % (off, len(self.stack)))
        struct.pack_into('<I', self.stack, off, u32(v))

    def discard(self, n):
        if n > len(self.stack):
            raise VMError('stack discard underflow (%d > %d)' % (n, len(self.stack)))
        del self.stack[len(self.stack) - n:]

    def frame_base(self):
        return self.frames[-1] if self.frames else 0

    def frame_off(self, tag, raw):
        base = self.frame_base()
        below = tag in (0x103, 0x129)
        r = s32(raw)
        return base - r if below else base + r

    # ---- state access ----
    def get_int(self, i):
        return self.integers.get(i, 0)

    def set_int(self, i, v):
        self.integers[i] = s32(v)

    def get_bit(self, i):
        return 1 if self.bits.get(i, False) else 0

    def set_bit(self, i, v):
        self.bits[i] = (v != 0)

    def get_float(self, i):
        return self.floats.get(i, 0.0)

    def set_float(self, i, v):
        self.floats[i] = f32(v)

    def data_word(self, off):
        if off < 0 or off + 4 > len(self.img.data):
            raise VMError('data word outside segment at %#x' % off)
        return struct.unpack_from('<i', self.img.data, off)[0]

    def set_data_word(self, off, v):
        if off < 0 or off + 4 > len(self.img.data):
            raise VMError('data word outside segment at %#x' % off)
        struct.pack_into('<I', self.img.data, off, u32(v))

    # ---- integer expression ----
    def read_cell(self, cell):
        k = cell[0]
        if k in ('val', 'lit'):
            return cell[1]
        if k == 'frame':
            return s32(self.read_at(cell[1]))
        if k == 'data':
            return self.data_word(cell[1])
        if k == 'int':
            return self.get_int(cell[1])
        if k == 'bit':
            return self.get_bit(cell[1])
        raise VMError('bad cell %r' % (cell,))

    def write_cell(self, cell, v):
        k = cell[0]
        if k == 'data':
            self.set_data_word(cell[1], v)
        elif k == 'frame':
            self.write_at(cell[1], v)
        elif k == 'int':
            self.set_int(cell[1], v)
        elif k == 'bit':
            self.set_bit(cell[1], v)
        elif k == 'lit':
            pass
        else:
            raise VMError('cannot assign to %s' % k)

    def finish_int(self, value):
        value = s32(value)
        self.set_int(4096, value)
        self.result = u32(value)
        self.condition = (value != 0)
        return value

    def eval_int(self, expr, depth=0):
        if depth >= 64:
            raise VMError('eval depth')
        if expr['kind'] != 0x200:
            raise VMError('not an int expr')
        terms = expr['terms']
        cells = []
        for t in terms:
            kind = t[0]
            if kind == 'scalar':
                tag, raw = t[1], t[2]
                if tag == 0x100:
                    cells.append(('lit', s32(raw)))
                elif tag == 0x10e:
                    if raw >= len(self.sc.labels):
                        raise VMError('label operand oob %d' % raw)
                    cells.append(('val', self.sc.labels[raw]))
                elif tag == 0x10f:
                    if raw <= 6:
                        cells.append(('val', s32(self.sys_int[raw])))
                    elif raw <= 10:
                        cells.append(('val', trunc_i32(bits_f32(self.sys_float[raw - 7]))))
                    else:
                        cells.append(('val', 0))
                elif tag in (0x103, 0x108, 0x10a, 0x129, 0x12c):
                    cells.append(('frame', self.frame_off(tag, raw)))
                elif tag in (0x104, 0x106):
                    cells.append(('data', s32(raw)))
                else:
                    raise VMError('int scalar tag %#x unsupported' % tag)
            elif kind == 'indexed':
                tag, base, stride, idxs = t[1], t[2], t[3], t[4]
                two_d = tag in (0x111, 0x113)
                if len(idxs) == 1 and not two_d:
                    i0 = self.eval_int(idxs[0], depth + 1)
                    raw = u32(base + u32(s32(i0) * stride))
                elif len(idxs) == 2 and two_d:
                    i0 = self.eval_int(idxs[0], depth + 1)
                    i1 = self.eval_int(idxs[1], depth + 1)
                    raw = u32(base + u32(s32(i0) * stride) + u32(s32(i1) * 4))
                else:
                    raise VMError('bad indexed arity')
                if tag in (0x105, 0x110, 0x107, 0x111):
                    cells.append(('data', s32(raw)))
                elif tag == 0x109:
                    cells.append(('frame', self.frame_off(0x108, raw)))
                elif tag == 0x112:
                    cells.append(('frame', self.frame_off(0x10a, raw)))
                else:
                    cells.append(('frame', self.frame_off(0x10b, raw)))
            elif kind == 'nested':
                tag, sub = t[1], t[2]
                v = self.eval_int(sub, depth + 1)
                if tag == 0x200:
                    cells.append(('val', v))
                elif tag == 0x101:
                    cells.append(('int', u32(v)))
                elif tag == 0x102:
                    cells.append(('bit', u32(v)))
                else:
                    raise VMError('nested tag %#x unsupported in int expr' % tag)
            elif kind == 'op':
                op = t[1]
                if op in (0x173, 0x174):
                    c = cells.pop()
                    old = self.read_cell(c)
                    v = s32(old + 1) if op == 0x173 else s32(old - 1)
                    self.write_cell(c, v)
                    cells.append(('val', v))
                elif op == 0x170:
                    rc = cells.pop(); lc = cells.pop()
                    v = self.read_cell(rc)
                    self.write_cell(lc, v)
                    cells.append(('val', v))
                else:
                    rc = cells.pop(); lc = cells.pop()
                    l = self.read_cell(lc); r = self.read_cell(rc)
                    bop = COMPOUND.get(op, op)
                    v = binary_int(bop, l, r)
                    if op in COMPOUND:
                        self.write_cell(lc, v)
                    cells.append(('val', v))
            else:
                raise VMError('bad term %r' % (t,))
        if len(cells) != 1:
            raise VMError('int expr produced %d values at %#x' % (len(cells), expr['pc']))
        return self.finish_int(self.read_cell(cells[0]))

    # ---- string expression ----
    def frame_word(self, distance):
        return self.read_at(self.frame_off(0x103, distance))

    def resolve_strref(self, raw):
        off = raw & 0x3fffffff
        sel = raw >> 30
        if sel == 0:
            return self.sc.cstring_text(off)
        if sel == 1:
            return self.sc.cstring_data(off)
        if sel == 2:
            return self.strings[off] if off < len(self.strings) else b''
        raw2 = self.frame_word(off)
        return self.resolve_strref(raw2)

    def append_operand(self, buf, entry):
        tag, val = entry[0], entry[1]
        if tag == 0:
            return
        if tag == 0x120:
            b = self.sc.cstring_text(val)
        elif tag == 0x125:
            b = self.sc.cstring_data(val)
        elif tag == 0x121:
            idx = val & 0x3fffffff
            if idx >= len(self.strings):
                return
            b = self.strings[idx]
        elif tag == 0x122:
            b = self.resolve_strref(self.frame_word(val))
        else:
            raise VMError('string operand tag %#x unsupported' % tag)
        if len(buf) + len(b) > 1023:
            raise VMError('string accumulator overflow')
        buf += b

    def eval_string(self, expr):
        entries = []
        buf = bytearray()
        for t in expr['terms']:
            kind = t[0]
            if kind == 'nested' and t[1] == 0x121:
                idx = self.eval_int(t[2])
                entries.append((0x121, u32(idx) | 0x80000000, t[2]['pc']))
            elif kind == 'scalar':
                entries.append((t[1], t[2], expr['pc']))
            elif kind == 'op' and 0x160 <= t[1] <= 0x172:
                if len(entries) < 2:
                    raise VMError('string expr underflow')
                top = entries.pop()
                second = entries[-1]
                if t[1] == 0x170:
                    self.append_operand(buf, top)
                    if second[0] == 0x121:
                        idx = second[1] & 0x3fffffff
                        if idx < len(self.strings):
                            self.strings[idx] = bytes(buf)
                    else:
                        raise VMError('string assign target tag %#x unsupported' % second[0])
                else:
                    self.append_operand(buf, second)
                    self.append_operand(buf, top)
                entries[-1] = (0, 0, expr['pc'])
            else:
                raise VMError('string expr term %r unsupported' % (t,))
        if not entries:
            raise VMError('empty string expr')
        tag, val, pc = entries[0]
        res = None
        if tag == 0x120:
            self.sc.cstring_text(val)
            res = val
        elif tag == 0x121:
            res = val
        elif tag == 0x122:
            res = self.frame_word(val)
        elif tag == 0x125:
            res = val | 0x40000000
        elif tag == 0x127:
            res = val | 0xc0000000
        if res is not None:
            self.result = u32(res)
        self.string_buffer = bytes(buf)
        return self.string_buffer

    # ---- float expression ----
    def read_fcell(self, c):
        k = c[0]
        if k == 'val':
            return c[1]
        if k == 'int':
            return float(self.get_int(c[1]))
        if k == 'bit':
            return float(self.get_bit(c[1]))
        if k == 'float':
            return self.get_float(c[1])
        if k == 'fint':
            return float(s32(self.read_at(c[1])))
        if k == 'ffloat':
            return bits_f32(self.read_at(c[1]))
        if k == 'sys':
            i = c[1]
            if i <= 6:
                return float(s32(self.sys_int[i]))
            if i <= 10:
                return bits_f32(self.sys_float[i - 7])
            return 0.0
        raise VMError('bad fcell')

    def write_fcell(self, c, v):
        k = c[0]
        if k == 'int':
            self.set_int(c[1], trunc_i32(v))
        elif k == 'bit':
            self.set_bit(c[1], trunc_i32(v) != 0)
        elif k == 'float':
            self.set_float(c[1], v)
        elif k == 'fint':
            self.write_at(c[1], trunc_i32(v))
        elif k == 'ffloat':
            self.write_at(c[1], f32_bits(v))
        elif k == 'sys':
            i = c[1]
            if i <= 6:
                self.sys_int[i] = u32(trunc_i32(v))
            elif i <= 10:
                self.sys_float[i - 7] = f32_bits(v)
        else:
            raise VMError('cannot assign fcell %s' % k)

    def eval_float(self, expr, depth=0):
        if expr['kind'] != 0x202:
            raise VMError('not float expr')
        cells = []
        for t in expr['terms']:
            kind = t[0]
            if kind == 'scalar':
                tag, raw = t[1], t[2]
                if tag == 0x100:
                    cells.append(('val', f32(float(s32(raw)))))
                elif tag == 0x12a:
                    cells.append(('val', bits_f32(raw)))
                elif tag == 0x10f:
                    cells.append(('sys', raw))
                elif tag in (0x103, 0x108):
                    cells.append(('fint', self.frame_off(tag, raw)))
                elif tag in (0x129, 0x12c):
                    cells.append(('ffloat', self.frame_off(tag, raw)))
                else:
                    raise VMError('float scalar tag %#x unsupported' % tag)
            elif kind == 'nested' and t[1] in (0x200, 0x101, 0x102, 0x12b):
                v = self.eval_int(t[2], 1)
                tag = t[1]
                if tag == 0x200:
                    cells.append(('val', f32(float(v))))
                elif tag == 0x101:
                    cells.append(('int', u32(v)))
                elif tag == 0x102:
                    cells.append(('bit', u32(v)))
                else:
                    cells.append(('float', u32(v)))
            elif kind == 'op':
                op = t[1]
                if op in (0x173, 0x174):
                    c = cells.pop()
                    old = self.read_fcell(c)
                    v = f32(old + 1.0) if op == 0x173 else f32(old - 1.0)
                    self.write_fcell(c, v)
                    cells.append(('val', v))
                elif op == 0x170:
                    rc = cells.pop(); lc = cells.pop()
                    v = self.read_fcell(rc)
                    self.write_fcell(lc, v)
                    cells.append(('val', v))
                else:
                    rc = cells.pop(); lc = cells.pop()
                    if op in COMPOUND:
                        r = self.read_fcell(rc); l = self.read_fcell(lc)
                        v = binary_float(COMPOUND[op], l, r)
                        self.write_fcell(lc, v)
                    else:
                        l = self.read_fcell(lc); r = self.read_fcell(rc)
                        v = binary_float(op, l, r)
                    cells.append(('val', v))
            else:
                raise VMError('float term %r unsupported' % (t,))
        if len(cells) != 1:
            raise VMError('float expr produced %d values' % len(cells))
        v = f32(self.read_fcell(cells[0]))
        self.result = f32_bits(v)
        self.condition = (v != 0.0)
        return v

    @staticmethod
    def h_enter_common(vm, pc, nargs):
        if nargs != 2:
            raise VMError('0x2081 expects 2 args, got %d' % nargs)
        slot = vm.peek_u32(4)
        name = vm.resolve_strref(vm.peek_u32(8))
        vm.enter_common(slot, name)

    @staticmethod
    def h_replace_main(vm, pc, nargs):
        if nargs != 1:
            raise VMError('0x2080 expects 1 arg, got %d' % nargs)
        name = vm.resolve_strref(vm.peek_u32(4))
        vm.replace_main(name)

    def advance_clock(self, ms):
        self.now_ms = (self.now_ms + ms) & 0xffffffff
        self.timers = [(t + ms) & 0xffffffff for t in self.timers]

    @staticmethod
    def h_reset_timer(vm, pc, nargs):
        slot = vm.peek_u32(4)
        if slot < 10:
            vm.timers[slot] = 0

    @staticmethod
    def h_query_timer(vm, pc, nargs):
        slot = vm.peek_u32(4)
        vm.sys_int[0] = vm.timers[slot] if slot < 10 else 0

    @staticmethod
    def h_mark_time(vm, pc, nargs):
        vm.marked_at = vm.now_ms

    @staticmethod
    def h_elapsed_time(vm, pc, nargs):
        vm.sys_int[0] = (vm.now_ms - getattr(vm, 'marked_at', 0)) & 0xffffffff

    @staticmethod
    def h_clock_s(vm, pc, nargs):
        vm.sys_int[0] = vm.now_ms // 1000

    @staticmethod
    def h_clock_ms(vm, pc, nargs):
        vm.sys_int[0] = vm.now_ms

    @staticmethod
    def h_clock_delta(vm, pc, nargs):
        vm.sys_int[0] = 16

    @staticmethod
    def h_rand(vm, pc, nargs):
        div = s32(vm.peek_u32(4))
        vm.rng_state = (vm.rng_state * 214013 + 2531011) & 0xffffffff
        r = (vm.rng_state >> 16) & 0x7fff
        vm.sys_int[0] = u32(r % div) if div > 0 else 0

    @staticmethod
    def h_register_callback(vm, pc, nargs):
        slot = vm.peek_u32(4) & 63
        target = vm.peek_u32(8)
        params = [vm.peek_u32(12), vm.peek_u32(16), vm.peek_u32(20)]
        vm.callbacks[slot] = {'slot': vm.slot, 'target': target, 'params': params,
                              'enabled': target != 0xffffffff}

    @staticmethod
    def h_call_callback(vm, pc, nargs):
        slot = vm.peek_u32(4) & 63
        cb = vm.callbacks.get(slot)
        if cb is None or not cb['enabled']:
            raise VMError('callback %d absent or disabled' % slot)
        vm.discard(4)
        vm.push_u32(vm.repeat_count)
        vm.push_u32(vm.pc + 2)
        vm.push_u32(vm.slot)
        vm.cross_calls.append(vm.slot)
        vm.slot = cb['slot']
        vm.pc = cb['target']
        vm.repeat_count = 0

    @staticmethod
    def h_disable_callback(vm, pc, nargs):
        slot = vm.peek_u32(4)
        if slot in vm.callbacks:
            vm.callbacks[slot]['enabled'] = False
            vm.callbacks[slot]['target'] = 0xffffffff

    @staticmethod
    def h_auto_callbacks(vm, pc, nargs):
        vm.callbacks_enabled = (vm.peek_u32(4) != 0)

    @staticmethod
    def h_arm_callback(vm, pc, nargs):
        pass

    # ---- scene / image model ----
    def find_image(self, name):
        if self.image_index is None:
            idx = {}
            root = 'G:/VGEmu/out/unpacked'
            for d, _, fs in os.walk(root):
                for f in fs:
                    idx.setdefault(f.lower(), os.path.join(d, f))
            self.image_index = idx
        return self.image_index.get(os.path.basename(name.replace('\\', '/')).lower())

    def image_info_of(self, name):
        key = os.path.basename(name.replace('\\', '/')).lower()
        if key in self.image_meta:
            return self.image_meta[key]
        path = self.find_image(name)
        info = None
        if path and path.lower().endswith('.pb3'):
            try:
                import pb3_decode
                data = open(path, 'rb').read()
                meta = pb3_decode.read_meta(data)
                info = (meta[0], meta[1], bool(meta[2]) if len(meta) > 2 else False)
            except Exception as e:
                info = (1280, 720, False)
        self.image_meta[key] = info
        return info

    @staticmethod
    def h_query_skipping(vm, pc, nargs):
        vm.sys_int[0] = 0

    @staticmethod
    def h_scene(vm, pc, nargs):
        cmd = vm.img.insns[vm.img.index[pc]][2]
        if cmd == 0x20:
            slot = vm.peek_u32(4) & 0xff
            if 20 <= slot <= 27:
                return  # transient voice-channel objects: pretend they finish immediately
            vm.objects[slot] = {'children': set(), 'image': None, 'draw': False}
        elif cmd == 0x21:
            slot = vm.peek_u32(4) & 0xff
            vm.objects.pop(slot, None)
        elif cmd == 0x22:
            slot = vm.peek_u32(4) & 0xff
            child = vm.peek_u32(8)
            obj = vm.objects.get(slot)
            if obj is not None and child < 768:
                obj['children'].add(child)
        elif cmd == 0x23:
            slot = vm.peek_u32(4) & 0xff
            child = vm.peek_u32(8)
            obj = vm.objects.get(slot)
            if obj is not None:
                obj['children'].discard(child)
        elif cmd == 0x2f:
            vm.objects.clear()
        elif cmd in (0x27, 0x28):
            slot = vm.peek_u32(4)
            second = s32(vm.peek_u32(8))
            if cmd == 0x27:
                exists = False
                obj = vm.objects.get(slot)
                if obj is not None:
                    if second < 0:
                        exists = True
                    else:
                        exists = second in obj['children']
                vm.sys_int[0] = 1 if exists else 0
            else:
                src = second & 0xff
                vm.objects.pop(slot, None)
                if src in vm.objects:
                    vm.objects[slot] = vm.objects.pop(src)
        elif cmd == 0x30:
            slot = vm.peek_u32(4) & 0xff
            name = vm.resolve_strref(vm.peek_u32(8)).decode('cp932', 'replace')
            ok = vm.find_image(name) is not None
            obj = vm.objects.get(slot)
            if obj is not None:
                obj['image'] = name if ok else None
            vm.sys_int[0] = 1 if ok else 0
        elif cmd == 0x35:
            slot = vm.peek_u32(4) & 0xff
            name = vm.resolve_strref(vm.peek_u32(8)).decode('cp932', 'replace')
            ok = vm.find_image(name) is not None
            vm.sys_int[0] = 1 if ok else 0
        elif cmd == 0x38:
            slot = vm.peek_u32(4) & 0xff
            child = vm.peek_u32(8)
            name = vm.resolve_strref(vm.peek_u32(12)).decode('cp932', 'replace')
            ok = vm.find_image(name) is not None
            obj = vm.objects.get(slot)
            if obj is not None and child in obj['children']:
                obj['image'] = name if ok else None
            vm.sys_int[0] = 1 if ok else 0
        elif cmd == 0x3b:
            slot = vm.peek_u32(4) & 0xff
            name = vm.resolve_strref(vm.peek_u32(8)).decode('cp932', 'replace')
            ok = vm.find_image(name) is not None
            obj = vm.objects.get(slot)
            if obj is not None:
                obj['image'] = name if ok else None
            vm.sys_int[0] = 1 if ok else 0
        elif cmd == 0x3f:
            pass
        elif cmd == 0x33:
            slot = vm.peek_u32(4) & 0xff
            obj = vm.objects.get(slot)
            info = None
            if obj is not None and obj.get('image'):
                info = vm.image_info_of(obj['image'])
            if info:
                vm.sys_int[0] = 1
                vm.sys_int[1] = info[0]
                vm.sys_int[2] = info[1]
                vm.sys_int[3] = 1 if info[2] else 0
            else:
                vm.sys_int[0] = 0
        elif cmd == 0x34:
            vm.sys_int[0] = 0
        elif cmd in (0x40, 0x50):
            slot = vm.peek_u32(4) & 0xff
            obj = vm.objects.get(slot)
            if obj is not None:
                obj['draw'] = True
        # others: no-op

    ACTION_MAP = {0x19c: 15, 0x19e: 16, 0x1a0: 0, 0x1a2: 1, 0x1a4: 7, 0x1a6: 8,
                  0x1a8: 6, 0x1aa: 9, 0x1ac: 10, 0x1ae: 11, 0x1b0: 12, 0x1b2: 13,
                  0x1b4: 14, 0x1b6: 2, 0x1b8: 3, 0x1ba: 4, 0x1bc: 5,
                  0x344: 22, 0x346: 23, 0x34a: 20}

    @staticmethod
    def h_append_text(vm, pc, nargs):
        slot = vm.peek_u32(4)
        raw = vm.peek_u32(12)
        try:
            b = vm.resolve_strref(raw)
        except VMError:
            b = b''
        txt = b.decode('cp932', 'replace')
        vm.text_log.append((slot, txt))
        print('TEXT[win %d]: %s' % (slot, txt))

    @staticmethod
    def h_wait(vm, pc, nargs):
        pass

    @staticmethod
    def h_seq_index(vm, pc, nargs):
        vm.sys_int[0] = 0

    @staticmethod
    def h_input_query(vm, pc, nargs):
        cmd = vm.img.insns[vm.img.index[pc]][2]
        action = VM.ACTION_MAP.get(cmd, 0)
        vm.input_polls += 1
        if vm.input_polls % 40 == 0:
            vm.input_released[0] = True
            vm.input_released[20] = True
        vm.sys_int[0] = 1 if vm.input_released.get(action) else 0
        vm.sys_int[4] = 1 if vm.input_held.get(action) else 0

    @staticmethod
    def h_input_consume(vm, pc, nargs):
        cmd = vm.img.insns[vm.img.index[pc]][2]
        # odd command: action = even command - 1
        action = VM.ACTION_MAP.get(cmd - 1)
        if action is not None:
            vm.input_released[action] = False

    @staticmethod
    def h_done_track(vm, pc, nargs):
        vm.sys_int[0] = 0xffffffff

    @staticmethod
    def h_zero_result(vm, pc, nargs):
        vm.sys_int[0] = 0

    @staticmethod
    def h_noop(vm, pc, nargs):
        pass

    # ---- script loading / transfer ----
    def load_script(self, name_bytes):
        name = name_bytes.decode('cp932', 'replace')
        key = name.lower()
        if key in self.loaded:
            return self.loaded[key]
        base = os.path.basename(name.replace('\\', '/'))
        path = os.path.join(self.script_dir, base)
        if not os.path.exists(path):
            raise VMError('script not found: %s (%s)' % (name, path))
        sc = Script(open(path, 'rb').read())
        self.loaded[key] = sc
        return sc

    def enter_common(self, slot, name_bytes):
        if slot >= 3:
            raise VMError('common slot out of range: %d' % slot)
        slot += 1
        if self.slot == slot or slot in self.cross_calls:
            raise VMError('cannot replace active common script')
        sc = self.load_script(name_bytes)
        img = Image(name_bytes.decode('cp932', 'replace'), sc)
        # transfer_stack: discard args, push repeat_count, return pc (pc+2), current slot
        self.discard(8)
        self.push_u32(self.repeat_count)
        self.push_u32(self.pc + 2)
        self.push_u32(self.slot)
        self.images[slot] = img
        self.cross_calls.append(self.slot)
        self.slot = slot
        self.pc = sc.entry_pc
        self.repeat_count = 0

    def replace_main(self, name_bytes):
        sc = self.load_script(name_bytes)
        img = Image(name_bytes.decode('cp932', 'replace'), sc)
        self.images[0] = img
        self.slot = 0
        self.pc = sc.entry_pc
        self.repeat_count = 0
        self.stack = bytearray()
        self.frames = []
        self.cross_calls = []

    def script_return(self):
        slot = self.peek_u32(4)
        nxt = self.peek_u32(8)
        repeat = self.peek_u32(12)
        if slot > 3 or not self.cross_calls or self.cross_calls[-1] != slot:
            raise VMError('invalid cross-script return (slot=%d)' % slot)
        self.discard(12)
        self.slot = slot
        self.repeat_count = repeat
        self.cross_calls.pop()
        self.pc = nxt

    # ---- execution ----
    def step(self):
        img = self.img
        pc = self.pc
        idx = img.index.get(pc)
        if idx is None:
            raise VMError('pc %#x not an instruction boundary' % pc)
        ins = img.insns[idx]
        k = ins[0]
        next_pc = ins[-1]
        if k == 'expr':
            kind = ins[1]
            if kind == 0x200:
                self.eval_int(ins[2])
            elif kind == 0x201:
                self.eval_string(ins[2])
            elif kind == 0x202:
                self.eval_float(ins[2])
        elif k == 'jump':
            next_pc = ins[2]
        elif k == 'longjump':
            next_pc = ins[3]
        elif k == 'cjump':
            op, target = ins[1], ins[2]
            if (op == 0x401 and not self.condition) or (op == 0x402 and self.condition):
                next_pc = target
        elif k == 'cmpjump':
            value, target = ins[2], ins[3]
            if u32(self.result) == u32(value):
                next_pc = target
        elif k == 'label':
            op, lidx = ins[1], ins[2]
            if lidx >= len(img.sc.labels):
                raise VMError('label index %d out of range' % lidx)
            next_pc = img.sc.labels[lidx]
            if op == 0x410:
                self.push_u32(ins[-1])
                self.frames.append(len(self.stack))
        elif k == 'stackadj':
            op, n = ins[1], ins[2]
            if op == 0x412:
                self.discard(n)
            elif op in (0x411, 0x413):
                if not self.frames:
                    raise VMError('return without caller')
                if op == 0x411:
                    discard_args = n
                else:
                    discard_args = (self.result & 0xffff) * 4
                ret = self.peek_u32(4)
                self.discard(4 + discard_args)
                self.frames.pop()
                next_pc = ret
        elif k == 'simple':
            op = ins[1]
            if op == 0x430:
                self.push_u32(self.result)
        elif k == 'stackimm':
            self.reserve(ins[3], ins[2])
        elif k == 'sret':
            self.script_return()
            return ('ok',)
        elif k == 'system':
            cmd = ins[2]
            if cmd == 0:
                self.pc = ins[-1]
                self.repeat_count = 0
                return ('yield',)
            nargs = self.count_args(idx)
            return ('system', pc, cmd, ins[-1], nargs)
        self.pc = next_pc
        return ('ok',)

    def count_args(self, idx):
        img = self.img
        n = 0
        i = idx - 1
        while i >= 0:
            if img.pcs[i] in img.targets:
                break
            ins = img.insns[i]
            k = ins[0]
            if k == 'simple' and ins[1] == 0x430:
                n += 1
            elif k == 'expr':
                pass
            else:
                break
            i -= 1
        return n

    def run_system(self, pc, cmd, end, nargs):
        self.advance_clock(16)
        h = self.handlers.get(cmd)
        before = (self.slot, self.pc)
        if h is not None:
            r = h(self, pc, nargs)
            if r == 'keep':
                return
            if (self.slot, self.pc) != before:
                return
        # default: consume args and advance
        self.discard(nargs * 4)
        self.pc = end


def load_names():
    names = {}
    for line in open('G:/VGEmu/ref/cmvs_rs/root_commands.txt', encoding='utf-8'):
        num, rest = line.split(' ', 1)
        names[int(num, 16)] = rest.split(' | ')[0]
    return names


def describe_stack(vm, n=8):
    out = []
    ln = len(vm.stack)
    for i in range(n):
        if ln < 4 * (i + 1):
            break
        w = vm.peek_u32(4 * (i + 1))
        sel = w >> 30
        off = w & 0x3fffffff
        s = '%08x' % w
        if sel == 0 and off < len(vm.sc.text):
            try:
                b = vm.sc.cstring_text(off)
                if b and all(x >= 0x20 for x in b):
                    s += '("' + b.decode('cp932', 'replace')[:26] + '")'
            except VMError:
                pass
        elif sel == 2:
            s += '(slot%d)' % off
        out.append(s)
    return ' '.join(out)


def run(path, trace=60, max_steps=200000000, entry=None, quiet=False, script_dir=SCRIPT_DIR):
    raw = open(path, 'rb').read()
    sc = Script(raw)
    vm = VM(sc, entry=entry, script_dir=script_dir)
    names = load_names()
    print('script %s: labels=%d code=%d data=%d text=%d entry=%#x' % (
        os.path.basename(path), sc.label_count, sc.code_size, sc.data_size, sc.text_size, sc.entry_pc))
    seen = {}
    steps = 0
    sys_count = 0
    last_sys = None
    same_count = 0
    while steps < max_steps:
        try:
            r = vm.step()
        except VMError as e:
            print('VM ERROR at slot=%d pc=%#x: %s' % (vm.slot, vm.pc, e))
            img = vm.img
            idx = img.index.get(vm.pc)
            if idx is not None:
                print('  insn:', str(img.insns[idx])[:200])
            print('  stack(top):', describe_stack(vm, 12))
            return
        steps += 1
        if r[0] == 'system':
            _, pc, cmd, end, nargs = r
            sys_count += 1
            name = names.get(cmd, '?')
            seen[cmd] = seen.get(cmd, 0) + 1
            if sys_count <= trace or seen[cmd] <= 2:
                print('#%d [%s] pc=%#06x cmd=%04x %-28s args=%d | %s' % (
                    sys_count, vm.img.name, pc, cmd, name, nargs, describe_stack(vm, 6)))
            key = (vm.slot, pc, cmd)
            if key == last_sys:
                same_count += 1
            else:
                last_sys = key
                same_count = 1
            if same_count == 400:
                print('SPIN at [%s] pc=%#x cmd=%04x -> simulate click' % (vm.img.name, pc, cmd))
                vm.input_released[0] = True
                vm.input_released[20] = True
                same_count = 0
            try:
                vm.run_system(pc, cmd, end, nargs)
            except VMError as e:
                print('SYSTEM ERROR cmd=%04x at [%s] pc=%#x: %s' % (cmd, vm.img.name, pc, e))
                return
            if sys_count > 400000:
                print('stopping: too many system calls')
                break
    print('done: steps=%d system_calls=%d slot=%d pc=%#x [%s]' % (steps, sys_count, vm.slot, vm.pc, vm.img.name))
    print('command histogram:')
    for cmd, cnt in sorted(seen.items(), key=lambda kv: -kv[1]):
        print('  %04x %-32s x%d' % (cmd, names.get(cmd, '?'), cnt))


if __name__ == '__main__':
    args = sys.argv[1:]
    path = args[0]
    opts = {}
    for a in args[1:]:
        if a.startswith('--'):
            k, _, v = a[2:].partition('=')
            opts[k] = v or '1'
    run(path,
        trace=int(opts.get('trace', 60)),
        max_steps=int(opts.get('max-steps', 5000000)),
        entry=int(opts['entry'], 16) if 'entry' in opts else None,
        quiet='quiet' in opts,
        script_dir=opts.get('script-dir', SCRIPT_DIR))
