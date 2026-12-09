import { describe, expect, it } from "vitest";
import {
  OPCODE_ACK,
  OPCODE_EVENT_STATE,
  OPCODE_GET_INFO,
  OPCODE_GET_LUT,
  OPCODE_GET_STATE,
  OPCODE_JSON_OR_LOG,
  OPCODE_REBOOT_ESP32,
  OPCODE_SEND_JSON,
  OPCODE_SET_STATE,
  buildFrame,
  decodeUsbJsonOrLog,
  encodePwmLutPayload,
  encodeUsbJsonPayload,
  packHidOutputReports,
} from "../src/codec.js";
import {
  EXPECTED_FLASH_SIZE_BYTES,
  WebInstallerWorkflow,
  sha256Hex,
} from "../src/installer_workflow.js";
import {
  DLightWebHidController,
  type WebHidPortLike,
} from "../src/webhid_controller.js";

class FakeWebHidPort implements WebHidPortLike {
  public opened = false;
  private listener: ((reportId: number, data: Uint8Array) => void) | null = null;
  private state: [number, number, number] = [0, 70, 50];

  public async open(): Promise<void> {
    this.opened = true;
  }

  public async close(): Promise<void> {
    this.opened = false;
  }

  public onInputReport(cb: (reportId: number, data: Uint8Array) => void): void {
    this.listener = cb;
  }

  public emitRawReport(reportId: number, data: Uint8Array): void {
    this.listener?.(reportId, data);
  }

  public emitFrame(frame: Uint8Array): void {
    for (const r of packHidOutputReports(frame)) {
      this.listener?.(r.reportId, r.payload);
    }
  }

  private txDecoder = new (class {
    private buf = new Uint8Array(0);
    public push(chunk: Uint8Array): Uint8Array[] {
      const m = new Uint8Array(this.buf.length + chunk.length);
      m.set(this.buf, 0);
      m.set(chunk, this.buf.length);
      this.buf = m;
      const out: Uint8Array[] = [];
      while (this.buf.length >= 4) {
        const tail = ((this.buf[2] ?? 0) << 8) | (this.buf[3] ?? 0);
        if (this.buf.length < 4 + tail) break;
        out.push(this.buf.slice(0, 4 + tail));
        this.buf = this.buf.slice(4 + tail);
      }
      return out;
    }
  })();

  public async sendReport(reportId: number, data: Uint8Array): Promise<void> {
    expect(reportId).toBe(data.length);
    for (const frame of this.txDecoder.push(data)) {
      const opcode = ((frame[4] ?? 0) << 8) | (frame[5] ?? 0);
      const seq = frame[frame.length - 3] ?? 0;

      if (opcode === OPCODE_GET_STATE) {
        this.emitFrame(
          buildFrame(OPCODE_GET_STATE, new Uint8Array(this.state), seq),
        );
      } else if (opcode === OPCODE_SET_STATE) {
        this.state = [frame[6] ?? 0, frame[7] ?? 0, frame[8] ?? 0];
        this.emitFrame(buildFrame(OPCODE_ACK, new Uint8Array(), seq));
      } else if (opcode === OPCODE_GET_INFO) {
        const enc = new TextEncoder();
        const strs = [
          "GLAMP001",
          "GLSN00000001",
          "Google",
          "FAKEID01",
          "FAKETOK1",
          "001122334455",
        ].map((s) => enc.encode(s));
        const hdr = new Uint8Array([1, 1, 0x30, 0, 0x65, 0, 0x65]);
        const buf = new Uint8Array(
          hdr.length + strs.reduce((a, b) => a + 1 + b.length, 0),
        );
        buf.set(hdr, 0);
        let p = hdr.length;
        for (const s of strs) {
          buf[p++] = s.length;
          buf.set(s, p);
          p += s.length;
        }
        this.emitFrame(buildFrame(OPCODE_GET_INFO, buf, seq));
      } else if (opcode === OPCODE_GET_LUT) {
        const lut = encodePwmLutPayload(
          1,
          Array.from({ length: 100 }, (_, i) => ({ warmDuty: i, coolDuty: i * 2 })),
        );
        this.emitFrame(buildFrame(OPCODE_ACK, new Uint8Array(), seq));
        this.emitFrame(buildFrame(OPCODE_GET_LUT, lut, 0xc7));
      } else if (opcode === OPCODE_REBOOT_ESP32) {
        // Real hardware (0x0752) invokes esp_restart() immediately without 0x07AC ACK
        const msg = new TextEncoder().encode("Connected with IP Address: 192.0.2.42");
        const lp = new Uint8Array(2 + msg.length);
        lp[0] = (msg.length >> 8) & 0xff;
        lp[1] = msg.length & 0xff;
        lp.set(msg, 2);
        this.emitFrame(buildFrame(OPCODE_EVENT_STATE, new Uint8Array(this.state), 0x01));
        this.emitFrame(buildFrame(OPCODE_JSON_OR_LOG, lp, 0x03));
      } else if (opcode === OPCODE_SEND_JSON) {
        const payload = frame.slice(6, frame.length - 3);
        const req = JSON.parse(decodeUsbJsonOrLog(payload)) as Record<string, unknown>;
        this.emitFrame(buildFrame(OPCODE_ACK, new Uint8Array(), seq));
        this.emitFrame(buildFrame(OPCODE_JSON_OR_LOG, payload, 0x10));
        this.emitFrame(
          buildFrame(
            OPCODE_JSON_OR_LOG,
            encodeUsbJsonPayload({
              commandId: "other_lan_client",
              status: "SUCCESS",
              swVersion: "0.0.0",
            }),
            0x11,
          ),
        );
        if (req["deviceId"] === "FAKETOK1") {
          const ctype = req["commandType"];
          if (ctype === "QUERY_DEVICE_INFO") {
            this.emitFrame(
              buildFrame(
                OPCODE_JSON_OR_LOG,
                encodeUsbJsonPayload({
                  commandId: req["commandId"],
                  deviceId: "FAKETOK1",
                  status: "SUCCESS",
                  swVersion: "3.0.4",
                  hwVersion: "1.2",
                  deviceModel: "GLAMP001",
                }),
                0x11,
              ),
            );
          } else if (ctype === "SSID_CONNECT" || ctype === "UPDATE") {
            this.emitFrame(
              buildFrame(
                OPCODE_JSON_OR_LOG,
                encodeUsbJsonPayload({
                  commandId: req["commandId"],
                  deviceId: "FAKETOK1",
                  status: "SUCCESS",
                  swVersion: "3.0.4",
                }),
                0x11,
              ),
            );
          }
        }
      }
    }
  }
}

describe("WebHID Controller & Fail-Closed WebSerial Installer", () => {
  it("supports off-safe state updates, touch streaming, info, and LUT over WebHID", async () => {
    const port = new FakeWebHidPort();
    const ctrl = new DLightWebHidController(port);
    await ctrl.connect();
    expect(port.opened).toBe(true);

    // Calling queryEsp32Info before getDeviceInfo exercises auto-discovery of localDeviceId
    const espInfo = await ctrl.queryEsp32Info();
    expect(espInfo["swVersion"]).toBe("3.0.4");

    const info = await ctrl.getDeviceInfo();
    expect(info.model).toBe("GLAMP001");

    // Stage brightness & warmth while lamp remains OFF, then turn ON explicitly
    const updated = await ctrl.setState({ brightness: 33, colorTempRaw: 25 });
    expect(updated.power).toBe(false);
    expect(updated.brightness).toBe(33);
    expect(updated.colorTempRaw).toBe(25);

    const poweredOn = await ctrl.setState({ power: true });
    expect(poweredOn.power).toBe(true);

    const lut = await ctrl.getPwmLut();
    expect(lut.entries).toHaveLength(100);

    const wifiAck = await ctrl.provisionWifiOverUsb("LabWifi", "fake-pass");
    expect(wifiAck["status"]).toBe("SUCCESS");

    const otaAck = await ctrl.triggerUsbOtaUpdate("http://192.0.2.1:8080/fw.bin", "3.0.5");
    expect(otaAck["status"]).toBe("SUCCESS");
    const otaAckNoVer = await ctrl.triggerUsbOtaUpdate("http://192.0.2.1:8080/fw2.bin");
    expect(otaAckNoVer["status"]).toBe("SUCCESS");

    const logs: string[] = [];
    ctrl.onEsp32Log((line) => logs.push(line));
    await ctrl.rebootEsp32OverUsb();
    expect(logs.some((l) => l.includes("192.0.2.42"))).toBe(true);

    const touches: number[] = [];
    ctrl.onTouchEvent((f) => {
      if (f.brightness !== null) touches.push(f.brightness);
    });
    // Out-of-range reportId (0x40) and bad-CRC frame must be safely ignored
    port.emitRawReport(0x40, new Uint8Array(7));
    port.emitRawReport(
      0x0c,
      new Uint8Array([0x55, 0xaa, 0x00, 0x08, 0x07, 0x12, 1, 50, 77, 1, 0xff, 0xff]),
    );
    port.emitFrame(
      buildFrame(OPCODE_EVENT_STATE, new Uint8Array([1, 50, 88]), 0x99),
    );
    expect(touches).toEqual([88]);

    await ctrl.disconnect();
    expect(port.opened).toBe(false);
  });

  it("provisions Wi-Fi over USB, auto-reboots ESP32 (0x0752), survives malformed 0x0742 boot logs, and resolves DHCP IP", async () => {
    const port = new FakeWebHidPort();
    const ctrl = new DLightWebHidController(port);
    await ctrl.connect();

    // Inject truncated/non-JSON 0x0742 boot chatter — must never throw inside inputreport!
    port.emitFrame(buildFrame(OPCODE_JSON_OR_LOG, new Uint8Array([0xff, 0xff, 0x41]), 0x02));
    port.emitFrame(
      buildFrame(
        OPCODE_JSON_OR_LOG,
        new Uint8Array([0x00, 0x0b, ...new TextEncoder().encode('"status":no')]),
        0x03,
      ),
    );

    const res = await ctrl.provisionWifiAndAwaitIp("LabWifi", "fake-pass", 500);
    expect(res.status).toBe("SUCCESS");
    expect(res.ipAddress).toBe("192.0.2.42");

    const ip2 = await ctrl.rebootAndAwaitIp(500);
    expect(ip2).toBe("192.0.2.42");

    // Verify clean timeout behavior when device does not emit an IP or reply
    const silentPort: WebHidPortLike = {
      open: async () => undefined,
      close: async () => undefined,
      sendReport: async () => undefined,
      onInputReport: () => undefined,
    };
    const silentCtrl = new DLightWebHidController(silentPort);
    await expect(
      silentCtrl.request(OPCODE_GET_STATE, new Uint8Array(), OPCODE_GET_STATE, true, undefined, 25),
    ).rejects.toThrow(/Timed out/);
    expect(await silentCtrl.tryQueryEsp32Info(25)).toBeNull();
    expect(await silentCtrl.rebootAndAwaitIp(25)).toBeNull();

    // Verify optional inter-report Megawin FIFO pacing in DLightWebHidController
    const stamps: number[] = [];
    const pacedPort = new FakeWebHidPort();
    const origSend = pacedPort.sendReport.bind(pacedPort);
    pacedPort.sendReport = async (rid: number, d: Uint8Array): Promise<void> => {
      stamps.push(Date.now());
      await origSend(rid, d);
    };
    const pacedCtrl = new DLightWebHidController(pacedPort, { reportPaceMs: 8 });
    await pacedCtrl.connect();
    await pacedCtrl.queryEsp32Info();
    expect(stamps.length).toBeGreaterThanOrEqual(3);
  });

  it("enforces fail-closed 4 MiB backup-before-flash and lossless restore in WebSerial workflow", async () => {
    const stockFlash = new Uint8Array(EXPECTED_FLASH_SIZE_BYTES).fill(0x5a);
    const writes: Array<{ offset: number; length: number }> = [];
    const currentFlash = stockFlash.slice();

    let mac = "00:11:22:33:44:55";
    let readLength = EXPECTED_FLASH_SIZE_BYTES;
    const fakeLoader = {
      readMac: async () => mac,
      readFlash: async (offset: number, size: number) =>
        currentFlash.slice(offset, offset + Math.min(size, readLength)),
      writeFlashRegions: async (
        regions: ReadonlyArray<{ offset: number; data: Uint8Array }>,
      ) => {
        for (const r of regions) {
          currentFlash.set(r.data, r.offset);
          writes.push({ offset: r.offset, length: r.data.length });
        }
      },
    };

    const wf = new WebInstallerWorkflow(fakeLoader);

    // Must reject confirming download before backup is captured
    await expect(
      wf.confirmBackupDownloaded(new Uint8Array([1])),
    ).rejects.toThrow(/Capture factory backup first/);

    // Must reject truncated flash readback
    readLength = 1024;
    await expect(wf.captureFactoryBackup()).rejects.toThrow(/Expected 4194304/);
    readLength = EXPECTED_FLASH_SIZE_BYTES;

    // Must hard-refuse flashing before backup is captured & downloaded!
    await expect(
      wf.flashPigweed(new Uint8Array([1, 2]), new Uint8Array([3, 4])),
    ).rejects.toThrow(/verified 4 MiB backup/i);
    expect(writes).toHaveLength(0);

    // Capture backup, reject corrupted download SHA-256, then confirm valid SHA-256
    const backup = await wf.captureFactoryBackup();
    expect(backup.flashBytes.length).toBe(EXPECTED_FLASH_SIZE_BYTES);
    expect(backup.sha256).toBe(await sha256Hex(stockFlash));

    await expect(
      wf.confirmBackupDownloaded(new Uint8Array(EXPECTED_FLASH_SIZE_BYTES)),
    ).rejects.toThrow(/SHA-256/);

    await wf.confirmBackupDownloaded(backup.flashBytes);

    // Reject if ESP32 MAC changed between backup and flash
    mac = "DE:AD:BE:EF:00:01";
    await expect(
      wf.flashPigweed(new Uint8Array([1]), new Uint8Array([2])),
    ).rejects.toThrow(/changed since backup/);
    mac = "00:11:22:33:44:55";

    await wf.flashPigweed(new Uint8Array([1, 2, 3]), new Uint8Array([4, 5, 6]));
    expect(writes).toHaveLength(2);

    // Restore factory image rejects short files & MAC mismatches, then restores 4 MiB
    await expect(
      wf.restoreFactoryImage(new Uint8Array([1, 2]), "00:11:22:33:44:55"),
    ).rejects.toThrow(/4194304/);

    await expect(
      wf.restoreFactoryImage(backup.flashBytes, "AA:BB:CC:DD:EE:FF"),
    ).rejects.toThrow(/MAC mismatch/);

    await wf.restoreFactoryImage(backup.flashBytes, "00:11:22:33:44:55");
    expect(currentFlash).toEqual(stockFlash);
  });
});
