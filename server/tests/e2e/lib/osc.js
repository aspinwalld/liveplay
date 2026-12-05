// A small OSC 1.0/1.1 encoder and decoder for the OSC integration suites, with
// no npm dependency (docs/osc/OSC_DEV_GUIDE.md §9). Messages and bundles, every
// type LivePlay reads (i f s b h t d S c r m T F N I), and the two TCP framings:
// SLIP (double END) and the int32 length prefix.
//
// An argument is { type, value }: i f d c (a one-character string) r m (a
// 32-bit unsigned number) as numbers; h t as BigInt; s S as strings; b as a
// Buffer; T F N I have no value.
//
// From the command line, for trying things by hand:
//   node osc.js send <host> <port> <address> [<type> <value>]...   (T F N I take a placeholder value)
//   e.g. node server/tests/e2e/lib/osc.js send 127.0.0.1 4482 /liveplay/ping s hello
// sends one message over UDP and prints what comes back within a second.
'use strict';
const dgram = require('dgram');

const pad4 = (n) => (n + 3) & ~3;

function encString(s) {
  const b = Buffer.from(s, 'utf8');
  const out = Buffer.alloc(pad4(b.length + 1));
  b.copy(out);
  return out;
}

function encArg(a) {
  const b4 = () => Buffer.alloc(4);
  let b;
  switch (a.type) {
    case 'i': b = b4(); b.writeInt32BE(a.value); return b;
    case 'f': b = b4(); b.writeFloatBE(a.value); return b;
    case 'c': b = b4(); b.writeInt32BE(String(a.value).charCodeAt(0)); return b;
    case 'r': case 'm': b = b4(); b.writeUInt32BE(a.value >>> 0); return b;
    case 'h': b = Buffer.alloc(8); b.writeBigInt64BE(BigInt(a.value)); return b;
    case 't': b = Buffer.alloc(8); b.writeBigUInt64BE(BigInt(a.value)); return b;
    case 'd': b = Buffer.alloc(8); b.writeDoubleBE(a.value); return b;
    case 's': case 'S': return encString(a.value);
    case 'b': {
      const data = Buffer.from(a.value);
      b = Buffer.alloc(4 + pad4(data.length));
      b.writeInt32BE(data.length);
      data.copy(b, 4);
      return b;
    }
    case 'T': case 'F': case 'N': case 'I': return Buffer.alloc(0);
    default: throw new Error(`osc.js: no such type '${a.type}'`);
  }
}

// One message as a packet.
function message(address, args = []) {
  return Buffer.concat([encString(address), encString(',' + args.map(a => a.type).join('')), ...args.map(encArg)]);
}

// A bundle of packets (Buffers, from message() or bundle()); time 1n = now.
function bundle(elements, time = 1n) {
  const head = Buffer.alloc(8);
  head.writeBigUInt64BE(BigInt(time));
  const parts = [encString('#bundle'), head];
  for (const e of elements) {
    const size = Buffer.alloc(4);
    size.writeInt32BE(e.length);
    parts.push(size, e);
  }
  return Buffer.concat(parts);
}

function decString(buf, at) {
  const end = buf.indexOf(0, at);
  if (end < 0) throw new Error('osc.js: unterminated string');
  return [buf.toString('utf8', at, end), pad4(end + 1)];
}

// A packet: { address, args } or { bundle: true, time, elements }. Throws on
// anything malformed.
function decode(buf) {
  if (buf.length >= 8 && buf.toString('latin1', 0, 8) === '#bundle\0') {
    const time = buf.readBigUInt64BE(8);
    const elements = [];
    for (let at = 16; at < buf.length;) {
      const n = buf.readInt32BE(at);
      elements.push(decode(buf.subarray(at + 4, at + 4 + n)));
      at += 4 + n;
    }
    return { bundle: true, time, elements };
  }
  let [address, at] = decString(buf, 0);
  if (at >= buf.length) return { address, args: [] };
  let tags;
  [tags, at] = decString(buf, at);
  const args = [];
  for (const type of tags.slice(1)) {
    switch (type) {
      case 'i': args.push({ type, value: buf.readInt32BE(at) }); at += 4; break;
      case 'f': args.push({ type, value: buf.readFloatBE(at) }); at += 4; break;
      case 'c': args.push({ type, value: String.fromCharCode(buf.readInt32BE(at)) }); at += 4; break;
      case 'r': case 'm': args.push({ type, value: buf.readUInt32BE(at) }); at += 4; break;
      case 'h': args.push({ type, value: buf.readBigInt64BE(at) }); at += 8; break;
      case 't': args.push({ type, value: buf.readBigUInt64BE(at) }); at += 8; break;
      case 'd': args.push({ type, value: buf.readDoubleBE(at) }); at += 8; break;
      case 's': case 'S': { let v; [v, at] = decString(buf, at); args.push({ type, value: v }); break; }
      case 'b': {
        const n = buf.readInt32BE(at);
        args.push({ type, value: Buffer.from(buf.subarray(at + 4, at + 4 + n)) });
        at += 4 + pad4(n);
        break;
      }
      case 'T': case 'F': case 'N': case 'I': args.push({ type }); break;
      default: throw new Error(`osc.js: unknown type tag '${type}'`);
    }
  }
  return { address, args };
}

// Every message in a packet, bundles opened, in order.
function messages(packet) {
  return packet.bundle ? packet.elements.flatMap(messages) : [packet];
}

// ---- TCP framing ------------------------------------------------------------------

const END = 0xC0, ESC = 0xDB, ESC_END = 0xDC, ESC_ESC = 0xDD;

function slipFrame(packet, { leadingEnd = true } = {}) {
  const out = leadingEnd ? [END] : [];
  for (const b of packet) {
    if (b === END) out.push(ESC, ESC_END);
    else if (b === ESC) out.push(ESC, ESC_ESC);
    else out.push(b);
  }
  out.push(END);
  return Buffer.from(out);
}

function lengthFrame(packet) {
  const head = Buffer.alloc(4);
  head.writeInt32BE(packet.length);
  return Buffer.concat([head, packet]);
}

// Collects whole packets from a stream in either framing.
class SlipReader {
  constructor() { this.frame = []; this.esc = false; }
  feed(chunk) {
    const out = [];
    for (const b of chunk) {
      if (this.esc) { this.frame.push(b === ESC_END ? END : b === ESC_ESC ? ESC : b); this.esc = false; }
      else if (b === ESC) this.esc = true;
      else if (b === END) { if (this.frame.length) out.push(Buffer.from(this.frame)); this.frame = []; }
      else this.frame.push(b);
    }
    return out;
  }
}

// A length that is negative or over `max` (a SLIP END read as a length is
// negative) stops it for good, with the reason in `bad`: a test then fails
// on a missing answer rather than looping on a stream it can't follow.
class LengthReader {
  constructor(max = 16 << 20) { this.buf = Buffer.alloc(0); this.max = max; this.bad = null; }
  feed(chunk) {
    if (this.bad) return [];
    this.buf = Buffer.concat([this.buf, chunk]);
    const out = [];
    while (this.buf.length >= 4) {
      const n = this.buf.readInt32BE(0);
      if (n < 0 || n > this.max) {
        this.bad = `an impossible length prefix (${n}): is the stream in another framing?`;
        this.buf = Buffer.alloc(0);
        break;
      }
      if (this.buf.length < 4 + n) break;
      out.push(Buffer.from(this.buf.subarray(4, 4 + n)));
      this.buf = this.buf.subarray(4 + n);
    }
    return out;
  }
}

// "/liveplay/pong ,si 1 x" for a log line.
function describe(m) {
  const show = (a) => a.value === undefined ? a.type
    : Buffer.isBuffer(a.value) ? `<${a.value.length} bytes>` : String(a.value);
  return `${m.address} ,${m.args.map(a => a.type).join('')} ${m.args.map(show).join(' ')}`.trim();
}

module.exports = { message, bundle, decode, messages, slipFrame, lengthFrame, SlipReader, LengthReader, describe };

// ---- Command line -------------------------------------------------------------------

if (require.main === module) {
  const [cmd, host, port, address, ...rest] = process.argv.slice(2);
  if (cmd !== 'send' || !host || !port || !address || rest.length % 2) {
    console.error('usage: node osc.js send <host> <port> <address> [<type> <value>]...');
    process.exit(2);
  }
  const args = [];
  for (let k = 0; k < rest.length; k += 2) {
    const [type, raw] = [rest[k], rest[k + 1]];
    const value = 'ifdrm'.includes(type) ? Number(raw) : 'ht'.includes(type) ? BigInt(raw)
      : type === 'b' ? Buffer.from(raw, 'hex') : raw;
    args.push('TFNI'.includes(type) ? { type } : { type, value });
  }
  const sock = dgram.createSocket(host.includes(':') ? 'udp6' : 'udp4');
  sock.on('message', (buf) => {
    try { for (const m of messages(decode(buf))) console.log(describe(m)); }
    catch (e) { console.log(`(not OSC: ${e.message})`); }
  });
  sock.send(message(address, args), Number(port), host, (err) => {
    if (err) { console.error(String(err)); process.exit(1); }
    setTimeout(() => sock.close(), 1000);
  });
}
