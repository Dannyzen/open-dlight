/**
 * Pure TypeScript codec for the Google dLight 0x55AA USB HID byte-stream protocol.
 * SPDX-License-Identifier: Apache-2.0
 */

export const VENDOR_ID = 0x18d1;
export const PRODUCT_ID = 0x800b;

export const SYNC_BYTE_0 = 0x55;
export const SYNC_BYTE_1 = 0xaa;

export const OPCODE_PING = 0x0700;
export const OPCODE_GET_INFO = 0x0701;
export const OPCODE_SET_STATE = 0x0710;
export const OPCODE_GET_STATE = 0x0711;
export const OPCODE_EVENT_STATE = 0x0712;
export const OPCODE_SET_LUT = 0x0713;
export const OPCODE_GET_LUT = 0x0714;
export const OPCODE_COMMIT_LUT = 0x0715;
export const OPCODE_GET_TOUCH_CONFIG = 0x0730;
export const OPCODE_SEND_JSON = 0x0741;
export const OPCODE_JSON_OR_LOG = 0x0742;
export const OPCODE_START_TELEMETRY = 0x0750;
export const OPCODE_EVENT_TELEMETRY = 0x0751;
export const OPCODE_REBOOT_ESP32 = 0x0752;
export const OPCODE_ACK = 0x07ac;

/**
 * Megawin MG84FL54BD EasyPOD_UART v1.04 hooks HID Feature Report 0x40 to jump
 * into its 2 KB USB DFU ISP bootloader (0x0E6A:0x030B). Never transmit 0x40!
 */
export const FORBIDDEN_DFU_REPORT_ID = 0x40;

const MIN_TAIL_LEN = 5;
const MAX_TAIL_LEN = 1024;
const LUT_ENTRY_COUNT = 100;
export const DEFAULT_HID_TX_CHUNK_SIZE = 16;

export interface DLightFrame {
  readonly raw: Uint8Array;
  readonly opcode: number;
  readonly payload: Uint8Array;
  readonly seq: number;
  readonly crcReceived: number;
  readonly crcComputed: number;
  readonly crcValid: boolean;
  readonly power: boolean | null;
  readonly colorTempRaw: number | null;
  readonly brightness: number | null;
}

export interface DeviceInfoPayload {
  readonly headerHex: string;
  readonly model: string;
  readonly serial: string;
  readonly manufacturer: string;
  readonly deviceId: string;
  readonly macAddress: string;
}

export interface PwmLutEntry {
  readonly warmDuty: number;
  readonly coolDuty: number;
}

export interface HidOutputReport {
  readonly reportId: number;
  readonly payload: Uint8Array;
}

export function crc16Xmodem(data: Uint8Array): number {
  let crc = 0x0000;
  for (const byte of data) {
    crc ^= byte << 8;
    for (let bit = 0; bit < 8; bit++) {
      crc = (crc & 0x8000) !== 0 ? ((crc << 1) ^ 0x1021) & 0xffff : (crc << 1) & 0xffff;
    }
  }
  return crc;
}

export function buildFrame(opcode: number, payload: Uint8Array, seq: number): Uint8Array {
  if (opcode < 0 || opcode > 0xffff) {
    throw new RangeError(`opcode out of uint16 range: ${String(opcode)}`);
  }
  const tailLen = 2 + payload.length + 1 + 2;
  if (tailLen < MIN_TAIL_LEN || tailLen > MAX_TAIL_LEN) {
    throw new RangeError(`tailLen out of valid range: ${String(tailLen)}`);
  }
  const out = new Uint8Array(4 + tailLen);
  out[0] = SYNC_BYTE_0;
  out[1] = SYNC_BYTE_1;
  out[2] = (tailLen >> 8) & 0xff;
  out[3] = tailLen & 0xff;
  out[4] = (opcode >> 8) & 0xff;
  out[5] = opcode & 0xff;
  out.set(payload, 6);
  const seqOffset = 6 + payload.length;
  out[seqOffset] = seq & 0xff;
  const crc = crc16Xmodem(out.subarray(0, seqOffset + 1));
  out[seqOffset + 1] = (crc >> 8) & 0xff;
  out[seqOffset + 2] = crc & 0xff;
  return out;
}

export function assertSafeHidOutputReportId(reportId: number): void {
  if (reportId === FORBIDDEN_DFU_REPORT_ID) {
    throw new RangeError(
      "Refusing HID Report ID 0x40 (triggers MG84FL54BD EasyPOD DFU ISP bootloader)",
    );
  }
  if (reportId < 1 || reportId > 0x3f) {
    throw new RangeError(`HID Output Report ID out of range 1..63: ${String(reportId)}`);
  }
}

export function packHidOutputReports(
  frame: Uint8Array,
  maxChunkSize: number = DEFAULT_HID_TX_CHUNK_SIZE,
): HidOutputReport[] {
  if (frame.length === 0) {
    throw new RangeError("Cannot pack empty frame");
  }
  const step = Math.max(1, Math.min(0x3f, maxChunkSize));
  const reports: HidOutputReport[] = [];
  for (let offset = 0; offset < frame.length; offset += step) {
    const slice = frame.subarray(offset, Math.min(offset + step, frame.length));
    reports.push({ reportId: slice.length, payload: new Uint8Array(slice) });
  }
  return reports;
}

function parseInfoStrings(payload: Uint8Array): { headerHex: string; strings: string[] } {
  if (payload.length < 8) {
    throw new RangeError(`0x0701 payload too short (${String(payload.length)}B)`);
  }
  const headerHex = Array.from(payload.subarray(0, 7))
    .map((b) => b.toString(16).padStart(2, "0"))
    .join(" ");

  const dec = new TextDecoder();
  const view = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
  const strings: string[] = [];
  let idx = 7;
  while (idx < payload.length && strings.length < 6) {
    const slen = view.getUint8(idx);
    idx += 1;
    if (idx + slen > payload.length) {
      throw new RangeError("Truncated length-prefixed string in 0x0701 payload");
    }
    strings.push(dec.decode(payload.subarray(idx, idx + slen)));
    idx += slen;
  }
  if (strings.length < 6) {
    throw new RangeError(`Expected 6 strings in 0x0701 payload, got ${String(strings.length)}`);
  }
  return { headerHex, strings };
}

export function parseDeviceInfo(payload: Uint8Array): DeviceInfoPayload {
  const { headerHex, strings } = parseInfoStrings(payload);
  const [model = "", serial = "", manufacturer = "", deviceId = "", , rawMac = ""] = strings;
  const macAddress =
    rawMac.length === 12
      ? Array.from({ length: 6 }, (_, i) => rawMac.slice(i * 2, i * 2 + 2)).join(":")
      : rawMac;

  // strings[4] (localDeviceId) is omitted from public DeviceInfoPayload so JSON/UI logs stay redacted.
  return {
    headerHex,
    model,
    serial,
    manufacturer,
    deviceId,
    macAddress,
  };
}

export function extractLocalDeviceId(payload: Uint8Array): string {
  const { strings } = parseInfoStrings(payload);
  return strings[4] ?? "";
}

export function encodeUsbJsonPayload(command: Record<string, unknown>): Uint8Array {
  const raw = new TextEncoder().encode(JSON.stringify(command));
  const out = new Uint8Array(2 + raw.length);
  const view = new DataView(out.buffer);
  view.setUint16(0, raw.length, false);
  out.set(raw, 2);
  return out;
}

export function decodeUsbJsonOrLog(payload: Uint8Array): string {
  if (payload.length < 2) {
    throw new RangeError(`Truncated 0x0742 payload (${String(payload.length)}B)`);
  }
  const view = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
  const declared = view.getUint16(0, false);
  if (payload.length < 2 + declared) {
    throw new RangeError("Truncated 0x0742 body");
  }
  return new TextDecoder().decode(payload.subarray(2, 2 + declared));
}

export function encodePwmLutPayload(
  tableId: number,
  entries: ReadonlyArray<PwmLutEntry>,
): Uint8Array {
  if (entries.length !== LUT_ENTRY_COUNT) {
    throw new RangeError(`PWM LUT requires 100 entries, got ${String(entries.length)}`);
  }
  const out = new Uint8Array(1 + LUT_ENTRY_COUNT * 4);
  const view = new DataView(out.buffer);
  out[0] = tableId & 0xff;
  let offset = 1;
  for (const entry of entries) {
    view.setUint16(offset, entry.warmDuty & 0xffff, false);
    view.setUint16(offset + 2, entry.coolDuty & 0xffff, false);
    offset += 4;
  }
  return out;
}

export function parsePwmLutPayload(payload: Uint8Array): {
  tableId: number;
  entries: PwmLutEntry[];
} {
  const expected = 1 + LUT_ENTRY_COUNT * 4;
  if (payload.length !== expected) {
    throw new RangeError(
      `Expected ${String(expected)} bytes for PWM LUT, got ${String(payload.length)}`,
    );
  }
  const view = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
  const tableId = view.getUint8(0);
  const entries: PwmLutEntry[] = [];
  for (let i = 0; i < LUT_ENTRY_COUNT; i++) {
    entries.push({
      warmDuty: view.getUint16(1 + i * 4, false),
      coolDuty: view.getUint16(3 + i * 4, false),
    });
  }
  return { tableId, entries };
}

export class FrameStreamDecoder {
  private buf = new Uint8Array(0);
  public discardedSyncBytes = 0;

  public feed(chunk: Uint8Array): DLightFrame[] {
    if (chunk.length > 0) {
      const merged = new Uint8Array(this.buf.length + chunk.length);
      merged.set(this.buf, 0);
      merged.set(chunk, this.buf.length);
      this.buf = merged;
    }

    const out: DLightFrame[] = [];
    while (this.buf.length >= 2) {
      if (this.buf[0] !== SYNC_BYTE_0) {
        this.buf = this.buf.slice(1);
        this.discardedSyncBytes += 1;
        continue;
      }
      if (this.buf[1] !== SYNC_BYTE_1) {
        this.buf = this.buf.slice(1);
        this.discardedSyncBytes += 1;
        continue;
      }
      if (this.buf.length < 4) {
        break;
      }
      const hdrView = new DataView(this.buf.buffer, this.buf.byteOffset, this.buf.byteLength);
      const tailLen = hdrView.getUint16(2, false);
      if (tailLen < MIN_TAIL_LEN || tailLen > MAX_TAIL_LEN) {
        this.buf = this.buf.slice(2);
        this.discardedSyncBytes += 2;
        continue;
      }
      const totalLen = 4 + tailLen;
      if (this.buf.length < totalLen) {
        break;
      }
      const raw = this.buf.slice(0, totalLen);
      this.buf = this.buf.slice(totalLen);
      out.push(parseSingleFrame(raw));
    }
    return out;
  }
}

function parseSingleFrame(raw: Uint8Array): DLightFrame {
  const view = new DataView(raw.buffer, raw.byteOffset, raw.byteLength);
  const opcode = view.getUint16(4, false);
  const payload = raw.slice(6, raw.length - 3);
  const seq = view.getUint8(raw.length - 3);
  const crcReceived = view.getUint16(raw.length - 2, false);
  const crcComputed = crc16Xmodem(raw.subarray(0, raw.length - 2));
  const crcValid = crcReceived === crcComputed;

  let power: boolean | null = null;
  let colorTempRaw: number | null = null;
  let brightness: number | null = null;
  if ((opcode === OPCODE_GET_STATE || opcode === OPCODE_EVENT_STATE) && payload.length === 3) {
    const pView = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
    power = pView.getUint8(0) !== 0;
    colorTempRaw = pView.getUint8(1);
    brightness = pView.getUint8(2);
  }

  return {
    raw,
    opcode,
    payload,
    seq,
    crcReceived,
    crcComputed,
    crcValid,
    power,
    colorTempRaw,
    brightness,
  };
}
