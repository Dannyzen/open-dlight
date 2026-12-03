/**
 * Google Lit Web Component (`<dlight-studio-app>`) providing:
 * 1) Zero-install Chrome WebHID controller for stock Google dLight (0x18d1:0x800b)
 * 2) Guided fail-closed WebSerial Pigweed installer backed by Espressif `esptool-js`
 * SPDX-License-Identifier: Apache-2.0
 */

import { ESPLoader, Transport } from "esptool-js";
import { LitElement, css, html } from "lit";
import { customElement, state } from "lit/decorators.js";
import { type DeviceInfoPayload, PRODUCT_ID, VENDOR_ID } from "./codec.js";
import {
  EXPECTED_FLASH_SIZE_BYTES,
  type EspBootloaderLike,
  WebInstallerWorkflow,
} from "./installer_workflow.js";
import { DLightWebHidController, type WebHidPortLike } from "./webhid_controller.js";

interface BrowserHIDDevice {
  readonly opened: boolean;
  open(): Promise<void>;
  close(): Promise<void>;
  sendReport(reportId: number, data: BufferSource): Promise<void>;
  addEventListener(
    type: "inputreport",
    listener: (ev: { reportId: number; data: DataView }) => void,
  ): void;
}

class BrowserHidAdapter implements WebHidPortLike {
  public constructor(private readonly dev: BrowserHIDDevice) {}
  public async open(): Promise<void> {
    if (!this.dev.opened) await this.dev.open();
  }
  public async close(): Promise<void> {
    if (this.dev.opened) await this.dev.close();
  }
  public async sendReport(reportId: number, data: Uint8Array): Promise<void> {
    const copy = new Uint8Array(data.byteLength);
    copy.set(data);
    await this.dev.sendReport(reportId, copy.buffer);
  }
  public onInputReport(cb: (reportId: number, data: Uint8Array) => void): void {
    this.dev.addEventListener("inputreport", (ev) => {
      cb(
        ev.reportId,
        new Uint8Array(ev.data.buffer, ev.data.byteOffset, ev.data.byteLength),
      );
    });
  }
}

@customElement("dlight-studio-app")
export class DLightStudioApp extends LitElement {
  public static override styles = css`
    :host {
      display: block;
      max-width: 880px;
      margin: 2rem auto;
      padding: 0 1.25rem;
    }
    .card {
      background: #161b22;
      border: 1px solid #30363d;
      border-radius: 12px;
      padding: 1.5rem;
      margin-bottom: 1.5rem;
    }
    .warn {
      background: #2d1b14;
      border-left: 4px solid #f85149;
      padding: 0.75rem 1rem;
      border-radius: 6px;
      margin-bottom: 1rem;
      font-size: 0.92rem;
    }
    button {
      background: #238636;
      color: #fff;
      border: none;
      border-radius: 6px;
      padding: 0.55rem 1rem;
      font-weight: 600;
      cursor: pointer;
      margin-right: 0.5rem;
    }
    button:disabled {
      opacity: 0.45;
      cursor: not-allowed;
    }
    .row {
      display: flex;
      align-items: center;
      gap: 1rem;
      margin: 0.75rem 0;
    }
    code {
      background: #0d1117;
      padding: 0.15rem 0.4rem;
      border-radius: 4px;
    }
  `;

  @state() private declare connected: boolean;
  @state() private declare power: boolean;
  @state() private declare brightness: number;
  @state() private declare warmth: number;
  @state() private declare deviceInfo: DeviceInfoPayload | null;
  @state() private declare statusLog: string;
  @state() private declare backupReady: boolean;

  private controller: DLightWebHidController | null = null;
  private installer: WebInstallerWorkflow | null = null;

  public constructor() {
    super();
    this.connected = false;
    this.power = false;
    this.brightness = 50;
    this.warmth = 50;
    this.deviceInfo = null;
    this.statusLog = "Ready. Leave 24V unplugged unless using an ADuM3160 USB isolator.";
    this.backupReady = false;
  }

  private async runWebSerialBackup(): Promise<void> {
    const nav = navigator as unknown as {
      serial?: { requestPort(): Promise<ConstructorParameters<typeof Transport>[0]> };
    };
    if (!nav.serial) {
      this.statusLog = "WebSerial requires Chrome or Edge on desktop.";
      return;
    }
    const serialPort = await nav.serial.requestPort();
    const transport = new Transport(serialPort, true);
    const loader = new ESPLoader({
      transport,
      baudrate: 460800,
      romBaudrate: 115200,
    });
    await loader.main();

    const adapter: EspBootloaderLike = {
      readMac: async () => await loader.chip.readMac(loader),
      readFlash: async (offset, size) => await loader.readFlash(offset, size),
      writeFlashRegions: async (regions) => {
        await loader.writeFlash({
          fileArray: regions.map((r) => ({
            address: r.offset,
            data: r.data,
          })),
          flashSize: "4MB",
          flashMode: "dio",
          flashFreq: "40m",
          eraseAll: false,
          compress: true,
        });
      },
    };

    const wf = new WebInstallerWorkflow(adapter);
    this.statusLog = "Reading 4 MiB factory ESP32 flash via esptool-js...";
    const backup = await wf.captureFactoryBackup();

    const copy = new Uint8Array(backup.flashBytes.byteLength);
    copy.set(backup.flashBytes);
    const blob = new Blob([copy.buffer], { type: "application/octet-stream" });
    const url = URL.createObjectURL(blob);
    const link = document.createElement("a");
    link.href = url;
    link.download = `dlight_${backup.macAddress.replace(/:/g, "")}_factory_4mb.bin`;
    link.click();
    URL.revokeObjectURL(url);

    await wf.confirmBackupDownloaded(backup.flashBytes);
    this.installer = wf;
    this.backupReady = wf.isFlashUnlocked;
    this.statusLog = `Verified 4 MiB factory backup (SHA-256: ${backup.sha256.slice(0, 16)}...).`;
    void this.installer;
  }

  private async connectWebHid(): Promise<void> {
    const nav = navigator as unknown as {
      hid?: {
        requestDevice(opts: {
          filters: Array<{ vendorId: number; productId: number }>;
        }): Promise<BrowserHIDDevice[]>;
      };
    };
    if (!nav.hid) {
      this.statusLog = "WebHID requires Chrome/Edge on desktop.";
      return;
    }
    const devices = await nav.hid.requestDevice({
      filters: [{ vendorId: VENDOR_ID, productId: PRODUCT_ID }],
    });
    const dev = devices[0];
    if (!dev) return;

    const ctrl = new DLightWebHidController(new BrowserHidAdapter(dev));
    ctrl.onTouchEvent((frame) => {
      if (frame.power !== null) this.power = frame.power;
      if (frame.brightness !== null) this.brightness = frame.brightness;
      if (frame.colorTempRaw !== null) this.warmth = frame.colorTempRaw;
    });
    await ctrl.connect();
    this.controller = ctrl;
    this.connected = true;
    this.deviceInfo = await ctrl.getDeviceInfo();
    const st = await ctrl.getState();
    this.power = st.power ?? false;
    this.brightness = st.brightness ?? 50;
    this.warmth = st.colorTempRaw ?? 50;
    this.statusLog = `Connected to ${this.deviceInfo.model} (${this.deviceInfo.serial})`;
  }

  private async updateLamp(patch: {
    power?: boolean;
    brightness?: number;
    colorTempRaw?: number;
  }): Promise<void> {
    if (!this.controller) return;
    const st = await this.controller.setState(patch);
    this.power = st.power ?? false;
    this.brightness = st.brightness ?? this.brightness;
    this.warmth = st.colorTempRaw ?? this.warmth;
  }

  public override render(): unknown {
    return html`
      <h1>open-dlight Studio</h1>
      <div class="warn">
        <strong>Electrical Isolation Rule:</strong> Do not connect the 24V barrel supply
        and an un-isolated host USB-C cable simultaneously without verifying VBUS or
        inserting an <code>ADuM3160</code> (12 Mb/s) USB isolator.
      </div>

      <div class="card">
        <h2>1. Stock Lamp Live Control (Chrome WebHID)</h2>
        <p>${this.statusLog}</p>
        <button @click=${() => void this.connectWebHid()} ?disabled=${this.connected}>
          ${this.connected ? "Connected (0x18d1:0x800b)" : "Connect Google dLight (WebHID)"}
        </button>
        ${this.connected
          ? html`
              <div class="row">
                <button @click=${() => void this.updateLamp({ power: !this.power })}>
                  Power: ${this.power ? "ON" : "OFF"}
                </button>
                <label>
                  Brightness (${this.brightness}%)
                  <input
                    type="range"
                    min="0"
                    max="100"
                    .value=${String(this.brightness)}
                    @change=${(e: Event) =>
                      void this.updateLamp({
                        brightness: Number((e.target as HTMLInputElement).value),
                      })}
                  />
                </label>
                <label>
                  Warmth (${this.warmth}/100)
                  <input
                    type="range"
                    min="0"
                    max="100"
                    .value=${String(this.warmth)}
                    @change=${(e: Event) =>
                      void this.updateLamp({
                        colorTempRaw: Number((e.target as HTMLInputElement).value),
                      })}
                  />
                </label>
              </div>
            `
          : null}
      </div>

      <div class="card">
        <h2>2. Repeatable Pigweed Firmware Installer (WebSerial / esptool-js)</h2>
        <p>
          Fail-closed contract: flashing is locked until a verified
          <code>${EXPECTED_FLASH_SIZE_BYTES}</code>-byte (4 MiB) factory backup is saved.
        </p>
        <button @click=${() => void this.runWebSerialBackup()}>
          Step 1: Dump &amp; Download 4 MiB Factory Backup (WebSerial)
        </button>
        <button ?disabled=${!this.backupReady}>
          Step 2: Flash Open Pigweed Dual-OTA Image
        </button>
      </div>
    `;
  }
}

export { WebInstallerWorkflow };
