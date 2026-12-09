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
import {
  DLightWebHidController,
  type WebHidPortLike,
  parseIpFromEsp32Log,
} from "./webhid_controller.js";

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
  private lastTxMs = 0;
  public constructor(private readonly dev: BrowserHIDDevice) {}
  public async open(): Promise<void> {
    if (!this.dev.opened) await this.dev.open();
  }
  public async close(): Promise<void> {
    if (this.dev.opened) await this.dev.close();
  }
  public async sendReport(reportId: number, data: Uint8Array): Promise<void> {
    const elapsed = performance.now() - this.lastTxMs;
    if (elapsed < 8) {
      await new Promise<void>((r) => setTimeout(r, 8 - elapsed));
    }
    const copy = new Uint8Array(data.byteLength);
    copy.set(data);
    await this.dev.sendReport(reportId, copy.buffer);
    this.lastTxMs = performance.now();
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
    .status-pill {
      background: #0d1117;
      border: 1px solid #30363d;
      border-left: 4px solid #58a6ff;
      padding: 0.65rem 0.9rem;
      border-radius: 6px;
      margin: 0.75rem 0;
      font-size: 0.92rem;
    }
    .status-pill.ok {
      border-left-color: #3fb950;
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
      flex-wrap: wrap;
      align-items: center;
      gap: 1rem;
      margin: 0.75rem 0;
    }
    input[type="text"],
    input[type="password"],
    input[type="url"] {
      background: #0d1117;
      color: #e6edf3;
      border: 1px solid #30363d;
      border-radius: 6px;
      padding: 0.45rem 0.65rem;
    }
    code {
      background: #0d1117;
      padding: 0.15rem 0.4rem;
      border-radius: 4px;
    }
  `;

  @state() private declare connected: boolean;
  @state() private declare busyWifi: boolean;
  @state() private declare power: boolean;
  @state() private declare brightness: number;
  @state() private declare warmth: number;
  @state() private declare deviceInfo: DeviceInfoPayload | null;
  @state() private declare esp32SwVersion: string;
  @state() private declare esp32IpAddress: string;
  @state() private declare wifiSsid: string;
  @state() private declare wifiPassword: string;
  @state() private declare wifiStatusLog: string;
  @state() private declare otaUrl: string;
  @state() private declare statusLog: string;
  @state() private declare backupReady: boolean;
  @state() private declare backupMac: string;

  private controller: DLightWebHidController | null = null;
  private partitionBinBytes: Uint8Array | null = null;
  private appBinBytes: Uint8Array | null = null;
  private restoreBinBytes: Uint8Array | null = null;

  public constructor() {
    super();
    this.connected = false;
    this.busyWifi = false;
    this.power = false;
    this.brightness = 50;
    this.warmth = 50;
    this.deviceInfo = null;
    this.esp32SwVersion = "";
    this.esp32IpAddress = "";
    this.wifiSsid = "";
    this.wifiPassword = "";
    this.wifiStatusLog =
      "Connect WebHID above first, then click 'Reboot ESP32 & Read IP' (if Wi-Fi is already saved) or enter SSID + Password to provision.";
    this.otaUrl = "";
    this.statusLog = "Ready. Leave 24V unplugged unless using an ADuM3160 USB isolator.";
    this.backupReady = false;
    this.backupMac = "";
  }

  private async withWebSerialBootloader<T>(
    fn: (adapter: EspBootloaderLike) => Promise<T>,
  ): Promise<T | null> {
    const nav = navigator as unknown as {
      serial?: { requestPort(): Promise<ConstructorParameters<typeof Transport>[0]> };
    };
    if (!nav.serial) {
      this.statusLog = "WebSerial requires Chrome or Edge on desktop.";
      return null;
    }
    const serialPort = await nav.serial.requestPort();
    const transport = new Transport(serialPort, true);
    try {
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
      return await fn(adapter);
    } finally {
      await transport.disconnect().catch(() => undefined);
    }
  }

  private async runWebSerialBackup(): Promise<void> {
    try {
      await this.withWebSerialBootloader(async (adapter) => {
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
        setTimeout(() => URL.revokeObjectURL(url), 1500);

        await wf.confirmBackupDownloaded(backup.flashBytes);
        this.backupReady = wf.isFlashUnlocked;
        this.backupMac = backup.macAddress;
        this.restoreBinBytes = backup.flashBytes;
        this.statusLog = `Verified 4 MiB factory backup for ${backup.macAddress} (SHA-256: ${backup.sha256.slice(0, 16)}...).`;
      });
    } catch (err) {
      this.statusLog = `WebSerial backup error: ${err instanceof Error ? err.message : String(err)}`;
    }
  }

  private async runWebSerialFlash(): Promise<void> {
    if (!this.backupReady || !this.restoreBinBytes) {
      this.statusLog = "Complete Step 1 (4 MiB factory backup) before flashing.";
      return;
    }
    if (!this.partitionBinBytes || !this.appBinBytes) {
      this.statusLog = "Select both partition-table.bin and open_dlight_ged7.bin first.";
      return;
    }
    const partBytes = this.partitionBinBytes;
    const appBytes = this.appBinBytes;
    const savedBackup = this.restoreBinBytes;
    try {
      await this.withWebSerialBootloader(async (adapter) => {
        const wf = new WebInstallerWorkflow(adapter);
        await wf.captureFactoryBackup();
        await wf.confirmBackupDownloaded(savedBackup);
        this.statusLog = "Flashing partition table (0x8000) and app image (0x20000)...";
        await wf.flashPigweed(partBytes, appBytes);
        this.statusLog = "ROM bootloader flash complete! Power-cycle the lamp to boot.";
      });
    } catch (err) {
      this.statusLog = `WebSerial flash error: ${err instanceof Error ? err.message : String(err)}`;
    }
  }

  private async runWebSerialRestore(): Promise<void> {
    if (!this.restoreBinBytes) {
      this.statusLog = "Select a 4,194,304-byte factory backup .bin file first.";
      return;
    }
    const image = this.restoreBinBytes;
    try {
      await this.withWebSerialBootloader(async (adapter) => {
        const mac = this.backupMac || (await adapter.readMac());
        const wf = new WebInstallerWorkflow(adapter);
        this.statusLog = `Restoring full 4 MiB factory flash to ${mac}...`;
        await wf.restoreFactoryImage(image, mac);
        this.statusLog = `Restored 4 MiB factory image cleanly on ${mac}!`;
      });
    } catch (err) {
      this.statusLog = `WebSerial restore error: ${err instanceof Error ? err.message : String(err)}`;
    }
  }

  private async connectWebHid(): Promise<void> {
    try {
      const nav = navigator as unknown as {
        hid?: {
          getDevices?: () => Promise<BrowserHIDDevice[]>;
          requestDevice(opts: {
            filters: Array<{ vendorId: number; productId: number }>;
          }): Promise<BrowserHIDDevice[]>;
        };
      };
      if (!nav.hid) {
        this.statusLog = "WebHID requires desktop Google Chrome or Edge.";
        return;
      }
      let devices = nav.hid.getDevices ? await nav.hid.getDevices() : [];
      devices = devices.filter((d) => Boolean(d));
      if (devices.length === 0) {
        devices = await nav.hid.requestDevice({
          filters: [{ vendorId: VENDOR_ID, productId: PRODUCT_ID }],
        });
      }
      const dev = devices[0];
      if (!dev) {
        this.statusLog =
          "No WebHID device selected. Note: if using an embedded IDE preview pane, open http://127.0.0.1:5173/ in full desktop Google Chrome so macOS shows the USB chooser.";
        return;
      }

      const ctrl = new DLightWebHidController(new BrowserHidAdapter(dev));
      ctrl.onTouchEvent((frame) => {
        if (frame.power !== null) this.power = frame.power;
        if (frame.brightness !== null) this.brightness = frame.brightness;
        if (frame.colorTempRaw !== null) this.warmth = frame.colorTempRaw;
      });
      ctrl.onEsp32Log((text) => {
        const ip = parseIpFromEsp32Log(text);
        if (ip) {
          this.esp32IpAddress = ip;
          this.wifiStatusLog = `Wi-Fi connected! Live LAN IP: ${ip}`;
        }
      });
      await ctrl.connect();
      try {
        const info = await ctrl.getDeviceInfo();
        const st = await ctrl.getState();
        const espInfo = await ctrl.tryQueryEsp32Info(2000);
        this.controller = ctrl;
        this.deviceInfo = info;
        this.esp32SwVersion = String(espInfo?.["swVersion"] ?? "standalone");
        this.power = st.power ?? false;
        this.brightness = st.brightness ?? 50;
        this.warmth = st.colorTempRaw ?? 50;
        this.connected = true;
        this.statusLog = `Connected to ${info.model} (MAC ${info.macAddress}, ESP32 SW ${this.esp32SwVersion || "standalone"})`;
        this.wifiStatusLog =
          "USB tunnel ready! Click 'Reboot ESP32 & Read IP' to read current Wi-Fi IP (~5s), or enter SSID + Password and click 'Provision Wi-Fi Over USB'.";
      } catch (innerErr) {
        await ctrl.disconnect().catch(() => undefined);
        this.controller = null;
        this.connected = false;
        throw innerErr;
      }
    } catch (err) {
      this.statusLog = `WebHID connection error: ${err instanceof Error ? err.message : String(err)}`;
    }
  }

  private async provisionWifi(): Promise<void> {
    if (!this.controller || !this.wifiSsid || this.busyWifi) return;
    const targetSsid = this.wifiSsid;
    const pass = this.wifiPassword;
    this.wifiPassword = "";
    this.busyWifi = true;
    this.wifiStatusLog = `Saving Wi-Fi '${targetSsid}' over USB (0x0741) and rebooting ESP32 (0x0752) to acquire DHCP IP (~5–8s)...`;
    try {
      const res = await this.controller.provisionWifiAndAwaitIp(targetSsid, pass, 12000);
      if (res.ipAddress) {
        this.esp32IpAddress = res.ipAddress;
        this.wifiStatusLog = `Wi-Fi '${targetSsid}' provisioned (${res.status})! Live LAN IP: ${res.ipAddress}`;
      } else {
        this.wifiStatusLog = `Wi-Fi '${targetSsid}' saved (${res.status}), but no DHCP IP arrived within 12s. Verify 2.4 GHz SSID/password (ESP32 does not support 5 GHz-only networks) and click 'Reboot ESP32 & Read IP'.`;
      }
    } catch (err) {
      this.wifiStatusLog = `Wi-Fi provision failed: ${err instanceof Error ? err.message : String(err)}`;
    } finally {
      this.busyWifi = false;
    }
  }

  private async rebootEsp32(): Promise<void> {
    if (!this.controller || this.busyWifi) return;
    this.busyWifi = true;
    this.wifiStatusLog =
      "Rebooting internal ESP32 over USB (0x0752)... waiting ~5s for Wi-Fi DHCP IP on 0x0742...";
    try {
      const ip = await this.controller.rebootAndAwaitIp(12000);
      if (ip) {
        this.esp32IpAddress = ip;
        this.wifiStatusLog = `ESP32 online! Live LAN IP: ${ip}`;
      } else {
        this.wifiStatusLog =
          "ESP32 rebooted, but no DHCP IP arrived within 12s (ensure 2.4 GHz Wi-Fi credentials are provisioned).";
      }
    } catch (err) {
      this.wifiStatusLog = `Reboot error: ${err instanceof Error ? err.message : String(err)}`;
    } finally {
      this.busyWifi = false;
    }
  }

  private async triggerUsbOta(): Promise<void> {
    if (!this.controller || !this.otaUrl) return;
    try {
      const ack = await this.controller.triggerUsbOtaUpdate(this.otaUrl);
      this.wifiStatusLog = `USB Dual-OTA (ota_1) UPDATE response: ${String(ack["status"] ?? "SENT")}`;
    } catch (err) {
      this.wifiStatusLog = `Dual-OTA error: ${err instanceof Error ? err.message : String(err)}`;
    }
  }

  private async updateLamp(patch: {
    power?: boolean;
    brightness?: number;
    colorTempRaw?: number;
  }): Promise<void> {
    if (!this.controller) return;
    try {
      const st = await this.controller.setState(patch);
      this.power = st.power ?? false;
      this.brightness = st.brightness ?? this.brightness;
      this.warmth = st.colorTempRaw ?? this.warmth;
    } catch (err) {
      this.statusLog = `Set state error: ${err instanceof Error ? err.message : String(err)}`;
    }
  }

  public override render(): unknown {
    return html`
      <h1>open-dlight Studio</h1>
      <div class="warn">
        <strong>Electrical Isolation Rule:</strong> Do not connect the 24V barrel supply
        and an un-isolated host USB-C cable simultaneously without verifying VBUS or
        inserting an <code>ADuM3160</code> (12 Mb/s) USB isolator. (Note: 5V USB powers
        the ESP32, Wi-Fi, and touch bar; unplug USB-C and plug in 24V to light the 14W LED ring!)
      </div>

      <div class="card">
        <h2>1. Stock &amp; Standalone Lamp Live Control (Chrome WebHID)</h2>
        <div class="status-pill ${this.connected ? "ok" : ""}">${this.statusLog}</div>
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
        <h2>2. Zero-SoftAP USB Wi-Fi &amp; Screwdriver-Free Dual-OTA (0x0741 / 0x0752)</h2>
        <p>
          Talks directly to the internal ESP32 over 5V USB power alone (2.4 GHz Wi-Fi).
          Provisioning saves credentials to NVS and automatically reboots the ESP32 so it
          reports its live DHCP IP.
        </p>
        <div class="status-pill ${this.esp32IpAddress ? "ok" : ""}">
          ${this.wifiStatusLog}
          ${this.esp32IpAddress
            ? html` — <strong>Live LAN IP:</strong> <code>${this.esp32IpAddress}</code>`
            : null}
        </div>
        <div class="row">
          <input
            type="text"
            placeholder="2.4 GHz Wi-Fi SSID"
            .value=${this.wifiSsid}
            @input=${(e: Event) => {
              this.wifiSsid = (e.target as HTMLInputElement).value;
            }}
          />
          <input
            type="password"
            placeholder="Wi-Fi Password"
            .value=${this.wifiPassword}
            @input=${(e: Event) => {
              this.wifiPassword = (e.target as HTMLInputElement).value;
            }}
          />
          <button
            ?disabled=${!this.connected || !this.wifiSsid || this.busyWifi}
            @click=${() => void this.provisionWifi()}
          >
            ${this.busyWifi ? "Working (~5s)..." : "Provision Wi-Fi Over USB"}
          </button>
          <button
            ?disabled=${!this.connected || this.busyWifi}
            @click=${() => void this.rebootEsp32()}
          >
            Reboot ESP32 &amp; Read IP
          </button>
        </div>
        <div class="row">
          <input
            type="url"
            placeholder="http://host:port/open_dlight_ota.bin"
            .value=${this.otaUrl}
            @input=${(e: Event) => {
              this.otaUrl = (e.target as HTMLInputElement).value;
            }}
          />
          <button ?disabled=${!this.connected || !this.otaUrl} @click=${() => void this.triggerUsbOta()}>
            Trigger Dual-OTA (ota_1) Over USB
          </button>
        </div>
      </div>

      <div class="card">
        <h2>3. Hardware Bootloader Backup &amp; Recovery (WebSerial / esptool-js)</h2>
        <p>
          Fail-closed contract: flashing is locked until a verified
          <code>${EXPECTED_FLASH_SIZE_BYTES}</code>-byte (4 MiB) factory backup is saved.
        </p>
        <button @click=${() => void this.runWebSerialBackup()}>
          Step 1: Dump &amp; Download 4 MiB Factory Backup (WebSerial)
        </button>
        <div class="row">
          <label>
            partition-table.bin
            <input
              type="file"
              accept=".bin"
              @change=${async (e: Event) => {
                const f = (e.target as HTMLInputElement).files?.[0];
                this.partitionBinBytes = f ? new Uint8Array(await f.arrayBuffer()) : null;
              }}
            />
          </label>
          <label>
            open_dlight_ged7.bin
            <input
              type="file"
              accept=".bin"
              @change=${async (e: Event) => {
                const f = (e.target as HTMLInputElement).files?.[0];
                this.appBinBytes = f ? new Uint8Array(await f.arrayBuffer()) : null;
              }}
            />
          </label>
          <button ?disabled=${!this.backupReady} @click=${() => void this.runWebSerialFlash()}>
            Step 2: Flash ROM Bootloader Partition + App Image
          </button>
        </div>
        <div class="row">
          <label>
            4 MiB Factory Backup (.bin)
            <input
              type="file"
              accept=".bin"
              @change=${async (e: Event) => {
                const f = (e.target as HTMLInputElement).files?.[0];
                this.restoreBinBytes = f ? new Uint8Array(await f.arrayBuffer()) : null;
              }}
            />
          </label>
          <button @click=${() => void this.runWebSerialRestore()}>
            Step 3: Restore Verified 4 MiB Factory Image
          </button>
        </div>
      </div>
    `;
  }
}

export { WebInstallerWorkflow };
