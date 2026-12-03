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
  OPCODE_SET_STATE,
  type PwmLutEntry,
  buildFrame,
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
  readonly resolve: (frame: DLightFrame) => void;
}

export class DLightWebHidController {
  private readonly decoder = new FrameStreamDecoder();
  private readonly waiters: PendingWaiter[] = [];
  private readonly touchListeners: Array<(frame: DLightFrame) => void> = [];
  private seq = 1;

  public constructor(private readonly port: WebHidPortLike) {
    this.port.onInputReport((reportId, data) => {
      if (reportId < 1 || reportId > 0x3f) return;
      const slice = data.subarray(0, Math.min(reportId, data.length));
      for (const frame of this.decoder.feed(slice)) {
        if (!frame.crcValid) continue;
        if (frame.opcode === OPCODE_EVENT_STATE) {
          for (const cb of this.touchListeners) cb(frame);
        }
        const idx = this.waiters.findIndex(
          (w) =>
            w.expectOpcode === frame.opcode && (!w.matchSeq || w.sentSeq === frame.seq),
        );
        if (idx >= 0) {
          const matched = this.waiters.splice(idx, 1)[0];
          matched?.resolve(frame);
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

  public async request(
    opcode: number,
    payload: Uint8Array = new Uint8Array(),
    expectOpcode: number = opcode,
    matchSeq = true,
  ): Promise<DLightFrame> {
    const sentSeq = this.seq & 0xff;
    this.seq = (this.seq + 1) & 0xff;
    const frame = buildFrame(opcode, payload, sentSeq);

    const responsePromise = new Promise<DLightFrame>((resolve) => {
      this.waiters.push({ expectOpcode, sentSeq, matchSeq, resolve });
    });

    for (const r of packHidOutputReports(frame)) {
      await this.port.sendReport(r.reportId, r.payload);
    }
    return responsePromise;
  }

  public async getDeviceInfo(): Promise<DeviceInfoPayload> {
    const frame = await this.request(OPCODE_GET_INFO, new Uint8Array(), OPCODE_GET_INFO);
    return parseDeviceInfo(frame.payload);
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
