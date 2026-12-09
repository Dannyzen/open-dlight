/**
 * High-level WebHID controller for stock Google dLight lamps (0x18d1:0x800b).
 * SPDX-License-Identifier: Apache-2.0
 */

import {
  type DLightFrame,
  type DeviceInfoPayload,
  FrameStreamDecoder,
  OPCODE_ACK,
  OPCODE_EVENT_STATE,
  OPCODE_GET_INFO,
  OPCODE_GET_LUT,
  OPCODE_GET_STATE,
  OPCODE_JSON_OR_LOG,
  OPCODE_REBOOT_ESP32,
  OPCODE_SEND_JSON,
  OPCODE_SET_STATE,
  type PwmLutEntry,
  assertSafeHidOutputReportId,
  buildFrame,
  decodeUsbJsonOrLog,
  encodeUsbJsonPayload,
  extractLocalDeviceId,
  packHidOutputReports,
  parseDeviceInfo,
  parsePwmLutPayload,
} from "./codec.js";

export interface WebHidPortLike {
  open(): Promise<void>;
  close(): Promise<void>;
  sendReport(reportId: number, data: Uint8Array): Promise<void>;
  onInputReport(cb: (reportId: number, data: Uint8Array) => void): void;
}

export interface SetStateOptions {
  readonly power?: boolean;
  readonly brightness?: number;
  readonly colorTempRaw?: number;
}

interface PendingWaiter {
  readonly expectOpcode: number;
  readonly sentSeq: number;
  readonly matchSeq: boolean;
  readonly predicate?: (frame: DLightFrame) => boolean;
  readonly resolve: (frame: DLightFrame) => void;
  readonly timer: ReturnType<typeof setTimeout>;
}

const IPV4_LOG_RE =
  /(?:Connected with IP Address:|IP:)\s*(\d{1,3}(?:\.\d{1,3}){3})/;

export function parseIpFromEsp32Log(text: string): string | null {
  const match = IPV4_LOG_RE.exec(text);
  const ip = match?.[1] ?? null;
  if (!ip || ip === "0.0.0.0") return null;
  return ip;
}

function tryDecodeLogText(payload: Uint8Array): string | null {
  try {
    return decodeUsbJsonOrLog(payload);
  } catch {
    return null;
  }
}

export class DLightWebHidController {
  private readonly decoder = new FrameStreamDecoder();
  private readonly waiters: PendingWaiter[] = [];
  private readonly touchListeners: Array<(frame: DLightFrame) => void> = [];
  private readonly logListeners: Array<(text: string) => void> = [];
  private cachedLocalId: string | null = null;
  private seq = 1;
  private readonly reportPaceMs: number;

  public constructor(
    private readonly port: WebHidPortLike,
    options?: { reportPaceMs?: number },
  ) {
    this.reportPaceMs = Math.max(0, options?.reportPaceMs ?? 0);
    this.port.onInputReport((reportId, data) => {
      if (reportId < 1 || reportId > 0x3f) return;
      const slice = data.subarray(0, Math.min(reportId, data.length));
      for (const frame of this.decoder.feed(slice)) {
        if (!frame.crcValid) continue;
        if (frame.opcode === OPCODE_EVENT_STATE) {
          for (const cb of this.touchListeners) cb(frame);
        } else if (frame.opcode === OPCODE_JSON_OR_LOG && frame.payload.length >= 2) {
          const text = tryDecodeLogText(frame.payload);
          if (text !== null) {
            for (const cb of this.logListeners) cb(text);
          }
        }
        const idx = this.waiters.findIndex(
          (w) =>
            w.expectOpcode === frame.opcode &&
            (!w.matchSeq || w.sentSeq === frame.seq) &&
            (!w.predicate || w.predicate(frame)),
        );
        if (idx >= 0) {
          const matched = this.waiters.splice(idx, 1)[0];
          if (matched) {
            clearTimeout(matched.timer);
            matched.resolve(frame);
          }
        }
      }
    });
  }

  public async connect(): Promise<void> {
    await this.port.open();
  }

  public async disconnect(): Promise<void> {
    await this.port.close();
  }

  public onTouchEvent(cb: (frame: DLightFrame) => void): void {
    this.touchListeners.push(cb);
  }

  public onEsp32Log(cb: (text: string) => void): () => void {
    this.logListeners.push(cb);
    return () => {
      const idx = this.logListeners.indexOf(cb);
      if (idx >= 0) this.logListeners.splice(idx, 1);
    };
  }

  public async request(
    opcode: number,
    payload: Uint8Array = new Uint8Array(),
    expectOpcode: number = opcode,
    matchSeq = true,
    predicate?: (frame: DLightFrame) => boolean,
    timeoutMs = 4000,
  ): Promise<DLightFrame> {
    const sentSeq = this.seq & 0xff;
    this.seq = (this.seq + 1) & 0xff;
    const frame = buildFrame(opcode, payload, sentSeq);

    const responsePromise = new Promise<DLightFrame>((resolve, reject) => {
      const waiter: PendingWaiter = {
        expectOpcode,
        sentSeq,
        matchSeq,
        ...(predicate ? { predicate } : {}),
        resolve,
        timer: setTimeout(() => {
          const idx = this.waiters.indexOf(waiter);
          if (idx >= 0) this.waiters.splice(idx, 1);
          reject(
            new Error(
              `Timed out waiting for USB response 0x${expectOpcode.toString(16)}`,
            ),
          );
        }, timeoutMs),
      };
      this.waiters.push(waiter);
    });

    const reports = packHidOutputReports(frame);
    for (let i = 0; i < reports.length; i++) {
      const r = reports[i];
      if (!r) continue;
      assertSafeHidOutputReportId(r.reportId);
      await this.port.sendReport(r.reportId, r.payload);
      if (this.reportPaceMs > 0 && i + 1 < reports.length) {
        await new Promise<void>((res) => setTimeout(res, this.reportPaceMs));
      }
    }
    return responsePromise;
  }

  public async getDeviceInfo(timeoutMs = 4000): Promise<DeviceInfoPayload> {
    const frame = await this.request(
      OPCODE_GET_INFO,
      new Uint8Array(),
      OPCODE_GET_INFO,
      true,
      undefined,
      timeoutMs,
    );
    this.cachedLocalId = extractLocalDeviceId(frame.payload);
    return parseDeviceInfo(frame.payload);
  }

  private async resolveLocalId(timeoutMs = 4000): Promise<string> {
    if (this.cachedLocalId !== null) return this.cachedLocalId;
    await this.getDeviceInfo(timeoutMs);
    return this.cachedLocalId ?? "";
  }

  public async sendEsp32Json(
    commandType: string,
    extra: Record<string, unknown> = {},
    timeoutMs = 4000,
  ): Promise<Record<string, unknown>> {
    const localId = await this.resolveLocalId(timeoutMs);
    const commandId = `${String(Date.now())}_${String(this.seq)}`;
    const payload = encodeUsbJsonPayload({
      commandId,
      deviceId: localId,
      commandType,
      ...extra,
    });

    const replyFrame = await this.request(
      OPCODE_SEND_JSON,
      payload,
      OPCODE_JSON_OR_LOG,
      false,
      (f) => {
        const text = tryDecodeLogText(f.payload);
        if (text === null || !text.includes('"status"')) return false;
        try {
          const parsed = JSON.parse(text) as Record<string, unknown>;
          return parsed["commandId"] === commandId;
        } catch {
          return false;
        }
      },
      timeoutMs,
    );
    return JSON.parse(decodeUsbJsonOrLog(replyFrame.payload)) as Record<string, unknown>;
  }

  public async queryEsp32Info(): Promise<Record<string, unknown>> {
    return this.sendEsp32Json("QUERY_DEVICE_INFO", { commands: [] });
  }

  public async tryQueryEsp32Info(
    timeoutMs = 2000,
  ): Promise<Record<string, unknown> | null> {
    try {
      return await this.sendEsp32Json("QUERY_DEVICE_INFO", { commands: [] }, timeoutMs);
    } catch {
      return null;
    }
  }

  public async provisionWifiOverUsb(
    ssid: string,
    password: string,
  ): Promise<Record<string, unknown>> {
    return this.sendEsp32Json("SSID_CONNECT", { ssid, password });
  }

  /**
   * Sends `SSID_CONNECT` (0x0741) to write NVS credentials, then reboots the
   * ESP32 via `0x0752` (`esp_restart()`) because stock `Google_Lamp` (`v3.0.4`)
   * logs `"sta mode already"` without emitting a new `IP_EVENT_STA_GOT_IP` log
   * unless rebooted. Resolves once `"Connected with IP Address: <ip>"` arrives.
   */
  public async provisionWifiAndAwaitIp(
    ssid: string,
    password: string,
    ipTimeoutMs = 12000,
  ): Promise<{ status: string; ipAddress: string | null }> {
    let earlyIp: string | null = null;
    const unsubEarly = this.onEsp32Log((line) => {
      const found = parseIpFromEsp32Log(line);
      if (found) earlyIp = found;
    });
    try {
      const ack = await this.provisionWifiOverUsb(ssid, password);
      const status = String(ack["status"] ?? "SUCCESS");
      if (earlyIp) {
        return { status, ipAddress: earlyIp };
      }
      const ipAddress = await this.rebootAndAwaitIp(ipTimeoutMs);
      return { status, ipAddress };
    } finally {
      unsubEarly();
    }
  }

  public async triggerUsbOtaUpdate(
    url: string,
    swVersion?: string,
  ): Promise<Record<string, unknown>> {
    return this.sendEsp32Json(
      "UPDATE",
      swVersion !== undefined ? { url, swVersion } : { url },
    );
  }

  public async rebootEsp32OverUsb(): Promise<void> {
    const sentSeq = this.seq & 0xff;
    this.seq = (this.seq + 1) & 0xff;
    const frame = buildFrame(OPCODE_REBOOT_ESP32, new Uint8Array(), sentSeq);
    for (const r of packHidOutputReports(frame)) {
      assertSafeHidOutputReportId(r.reportId);
      await this.port.sendReport(r.reportId, r.payload);
    }
  }

  public async rebootAndAwaitIp(ipTimeoutMs = 12000): Promise<string | null> {
    let unsub: (() => void) | null = null;
    const ipPromise = new Promise<string | null>((resolve) => {
      const timer = setTimeout(() => {
        unsub?.();
        resolve(null);
      }, ipTimeoutMs);
      unsub = this.onEsp32Log((line) => {
        const ip = parseIpFromEsp32Log(line);
        if (ip) {
          clearTimeout(timer);
          unsub?.();
          resolve(ip);
        }
      });
    });

    await this.rebootEsp32OverUsb();
    return ipPromise;
  }

  public async getState(): Promise<DLightFrame> {
    return this.request(OPCODE_GET_STATE, new Uint8Array(), OPCODE_GET_STATE);
  }

  public async setState(opts: SetStateOptions): Promise<DLightFrame> {
    const cur = await this.getState();
    const nextPower = opts.power ?? cur.power ?? false;
    const nextTemp = clamp0to100(opts.colorTempRaw ?? cur.colorTempRaw ?? 50);
    const nextBri = clamp0to100(opts.brightness ?? cur.brightness ?? 50);

    await this.request(
      OPCODE_SET_STATE,
      new Uint8Array([nextPower ? 1 : 0, nextTemp, nextBri]),
      OPCODE_ACK,
    );
    return this.getState();
  }

  public async getPwmLut(
    tableId = 1,
  ): Promise<{ tableId: number; entries: PwmLutEntry[] }> {
    const frame = await this.request(
      OPCODE_GET_LUT,
      new Uint8Array([tableId & 0xff]),
      OPCODE_GET_LUT,
      false,
    );
    return parsePwmLutPayload(frame.payload);
  }
}

function clamp0to100(value: number): number {
  return Math.max(0, Math.min(100, Math.round(value)));
}
