/**
 * Fail-closed WebSerial backup-before-flash & factory-restore state machine.
 * Uses Web Crypto SHA-256 and integrates cleanly with Espressif's `esptool-js`.
 * SPDX-License-Identifier: Apache-2.0
 */

export const EXPECTED_FLASH_SIZE_BYTES = 4 * 1024 * 1024;
export const OFFSET_PARTITION_TABLE = 0x00008000;
export const OFFSET_OTA0_APP = 0x00020000;

export interface EspBootloaderLike {
  readMac(): Promise<string>;
  readFlash(offset: number, size: number): Promise<Uint8Array>;
  writeFlashRegions(
    regions: ReadonlyArray<{ offset: number; data: Uint8Array }>,
  ): Promise<void>;
}

export interface CapturedBackup {
  readonly macAddress: string;
  readonly flashBytes: Uint8Array;
  readonly sha256: string;
}

export async function sha256Hex(data: Uint8Array): Promise<string> {
  const copy = new Uint8Array(data.byteLength);
  copy.set(data);
  const digest = await crypto.subtle.digest("SHA-256", copy.buffer);
  return Array.from(new Uint8Array(digest))
    .map((b) => b.toString(16).padStart(2, "0"))
    .join("");
}

export class WebInstallerWorkflow {
  private verifiedBackupSha256: string | null = null;
  private verifiedMac: string | null = null;
  private downloadConfirmed = false;

  public constructor(private readonly loader: EspBootloaderLike) {}

  public get isFlashUnlocked(): boolean {
    return this.verifiedBackupSha256 !== null && this.downloadConfirmed;
  }

  public async captureFactoryBackup(): Promise<CapturedBackup> {
    const macAddress = (await this.loader.readMac()).toUpperCase();
    const flashBytes = await this.loader.readFlash(0, EXPECTED_FLASH_SIZE_BYTES);
    if (flashBytes.byteLength !== EXPECTED_FLASH_SIZE_BYTES) {
      throw new Error(
        `Expected ${String(EXPECTED_FLASH_SIZE_BYTES)}-byte flash dump, got ${String(flashBytes.byteLength)}`,
      );
    }
    const sha256 = await sha256Hex(flashBytes);
    this.verifiedBackupSha256 = sha256;
    this.verifiedMac = macAddress;
    this.downloadConfirmed = false;
    return { macAddress, flashBytes, sha256 };
  }

  public async confirmBackupDownloaded(downloadedBytes: Uint8Array): Promise<void> {
    if (this.verifiedBackupSha256 === null) {
      throw new Error("Capture factory backup first before confirming download");
    }
    const actualSha = await sha256Hex(downloadedBytes);
    if (actualSha !== this.verifiedBackupSha256) {
      throw new Error("Downloaded backup SHA-256 does not match captured image");
    }
    this.downloadConfirmed = true;
  }

  public async flashPigweed(
    partitionTableBytes: Uint8Array,
    ota0AppBytes: Uint8Array,
  ): Promise<void> {
    if (!this.isFlashUnlocked) {
      throw new Error(
        "Refusing to erase or flash: capture and confirm a verified 4 MiB backup first.",
      );
    }
    const currentMac = (await this.loader.readMac()).toUpperCase();
    if (currentMac !== this.verifiedMac) {
      throw new Error(`Connected ESP32 MAC (${currentMac}) changed since backup`);
    }
    await this.loader.writeFlashRegions([
      { offset: OFFSET_PARTITION_TABLE, data: partitionTableBytes },
      { offset: OFFSET_OTA0_APP, data: ota0AppBytes },
    ]);
  }

  public async restoreFactoryImage(
    backupFlashBytes: Uint8Array,
    expectedMacAddress: string,
  ): Promise<void> {
    if (backupFlashBytes.byteLength !== EXPECTED_FLASH_SIZE_BYTES) {
      throw new Error(
        `Factory restore image must be exactly ${String(EXPECTED_FLASH_SIZE_BYTES)} bytes`,
      );
    }
    const liveMac = (await this.loader.readMac()).toUpperCase();
    if (liveMac !== expectedMacAddress.toUpperCase()) {
      throw new Error(
        `MAC mismatch: backup is for ${expectedMacAddress.toUpperCase()}, connected ESP32 is ${liveMac}`,
      );
    }
    await this.loader.writeFlashRegions([{ offset: 0x00000000, data: backupFlashBytes }]);
  }
}
