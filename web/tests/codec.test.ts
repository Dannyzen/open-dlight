import { describe, expect, it } from "vitest";
import {
  FORBIDDEN_DFU_REPORT_ID,
  FrameStreamDecoder,
  OPCODE_ACK,
  OPCODE_EVENT_STATE,
  OPCODE_EVENT_TELEMETRY,
  OPCODE_GET_INFO,
  OPCODE_GET_STATE,
  OPCODE_JSON_OR_LOG,
  OPCODE_REBOOT_ESP32,
  OPCODE_SEND_JSON,
  OPCODE_SET_LUT,
  OPCODE_START_TELEMETRY,
  assertSafeHidOutputReportId,
  buildFrame,
  crc16Xmodem,
  decodeUsbJsonOrLog,
  encodePwmLutPayload,
  encodeUsbJsonPayload,
  extractLocalDeviceId,
  packHidOutputReports,
  parseDeviceInfo,
  parsePwmLutPayload,
} from "../src/codec.js";

function hexToBytes(hex: string): Uint8Array {
  const clean = hex.replace(/\s+/g, "");
  const out = new Uint8Array(clean.length / 2);
  for (let i = 0; i < out.length; i++) {
    out[i] = Number.parseInt(clean.slice(i * 2, i * 2 + 2), 16);
  }
  return out;
}

describe("0x55AA TypeScript Codec", () => {
  it("matches hardware CRC-16/XMODEM and frame encoding byte-for-byte", () => {
    const hw = hexToBytes("55aa0008071201460d431f5d");
    expect(crc16Xmodem(hw.subarray(0, 10))).toBe(0x1f5d);
    const built = buildFrame(
      OPCODE_EVENT_STATE,
      new Uint8Array([0x01, 0x46, 0x0d]),
      0x43,
    );
    expect(built).toEqual(hw);
  });

  it("packs large frames into 16B FIFO-safe HID Output Reports and reassembles fragmented chunks", () => {
    const big = buildFrame(OPCODE_GET_INFO, new Uint8Array(67).fill(0x41), 0x09);
    const reports = packHidOutputReports(big);
    expect(reports.map((r) => r.reportId)).toEqual([16, 16, 16, 16, 12]);
    const wide = packHidOutputReports(big, 63);
    expect(wide.map((r) => r.reportId)).toEqual([63, 13]);

    const decoder = new FrameStreamDecoder();
    const noiseAndFrames = new Uint8Array([
      0x99,
      0x55,
      0x00,
      0x55,
      0xaa,
      0x00,
      0x01,
      ...hexToBytes("55aa0008071200460d44190e"),
      ...hexToBytes("55aa00080711011e2045"),
      ...(() => {
        const crc = crc16Xmodem(hexToBytes("55aa00080711011e2045"));
        return [(crc >> 8) & 0xff, crc & 0xff];
      })(),
      ...hexToBytes("55aa0008071201462249ffff"),
    ]);

    const out = [];
    for (let i = 0; i < noiseAndFrames.length; i += 4) {
      out.push(...decoder.feed(noiseAndFrames.subarray(i, i + 4)));
    }
    expect(decoder.discardedSyncBytes).toBe(7);
    expect(out).toHaveLength(3);
    expect(out[0]?.crcValid).toBe(true);
    expect(out[0]?.power).toBe(false);
    expect(out[0]?.brightness).toBe(13);
    expect(out[1]?.opcode).toBe(OPCODE_GET_STATE);
    expect(out[1]?.power).toBe(true);
    expect(out[2]?.crcValid).toBe(false);
  });

  it("parses 0x0701 DeviceInfo while redacting pairing token and validates errors", () => {
    const enc = new TextEncoder();
    const fields = [
      "GLAMP001",
      "GLSN00000001",
      "Google",
      "FAKEID01",
      "FAKETOK1",
      "001122334455",
    ].map((s) => enc.encode(s));

    const header = hexToBytes("01013000650065");
    const totalLen =
      header.length + fields.reduce((acc, f) => acc + 1 + f.length, 0);
    const payload = new Uint8Array(totalLen);
    payload.set(header, 0);
    let pos = header.length;
    for (const f of fields) {
      payload[pos++] = f.length;
      payload.set(f, pos);
      pos += f.length;
    }

    const info = parseDeviceInfo(payload);
    expect(info.model).toBe("GLAMP001");
    expect(info.macAddress).toBe("00:11:22:33:44:55");
    expect(JSON.stringify(info)).not.toContain("FAKETOK1");
    expect(extractLocalDeviceId(payload)).toBe("FAKETOK1");

    expect(OPCODE_SEND_JSON).toBe(0x0741);
    expect(OPCODE_JSON_OR_LOG).toBe(0x0742);
    expect(OPCODE_START_TELEMETRY).toBe(0x0750);
    expect(OPCODE_EVENT_TELEMETRY).toBe(0x0751);
    expect(OPCODE_REBOOT_ESP32).toBe(0x0752);
    expect(FORBIDDEN_DFU_REPORT_ID).toBe(0x40);
    assertSafeHidOutputReportId(1);
    assertSafeHidOutputReportId(0x3f);
    expect(() => assertSafeHidOutputReportId(0x40)).toThrow(/0x40/);
    expect(() => assertSafeHidOutputReportId(0)).toThrow(/range/);

    const usbJson = encodeUsbJsonPayload({ commandType: "QUERY_DEVICE_INFO" });
    expect(decodeUsbJsonOrLog(usbJson)).toBe('{"commandType":"QUERY_DEVICE_INFO"}');
    expect(() => decodeUsbJsonOrLog(new Uint8Array([0x00]))).toThrow(/Truncated/);
    expect(() => decodeUsbJsonOrLog(new Uint8Array([0x00, 0x10, 0x41]))).toThrow(
      /Truncated/,
    );

    expect(() => parseDeviceInfo(new Uint8Array([1, 2]))).toThrow(/short/);
    expect(() =>
      parseDeviceInfo(new Uint8Array([...header, 50, 1, 2])),
    ).toThrow(/Truncated/);
    expect(() =>
      parseDeviceInfo(new Uint8Array([...header, 1, 0x41])),
    ).toThrow(/Expected 6/);
    expect(() => buildFrame(0x1ffff, new Uint8Array(), 1)).toThrow(/range/);
    expect(() => packHidOutputReports(new Uint8Array())).toThrow(/empty/);
  });

  it("round-trips 100-step 16-bit PWM LUTs and ACK frames", () => {
    const entries = Array.from({ length: 100 }, (_, i) => ({
      warmDuty: i * 3,
      coolDuty: i * 7,
    }));
    const payload = encodePwmLutPayload(1, entries);
    const parsed = parsePwmLutPayload(payload);
    expect(parsed.tableId).toBe(1);
    expect(parsed.entries).toEqual(entries);

    const ack = new FrameStreamDecoder().feed(
      buildFrame(OPCODE_ACK, new Uint8Array(), 0x12),
    );
    expect(ack[0]?.opcode).toBe(OPCODE_ACK);
    expect(ack[0]?.crcValid).toBe(true);

    expect(() => encodePwmLutPayload(1, entries.slice(0, 3))).toThrow(/100/);
    expect(() => parsePwmLutPayload(new Uint8Array([1, 2]))).toThrow(/401/);

    const lutFrame = buildFrame(OPCODE_SET_LUT, payload, 3);
    expect(new FrameStreamDecoder().feed(lutFrame)[0]?.crcValid).toBe(true);
  });
});
