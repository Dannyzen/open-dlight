Feature: Fail-Closed Repeatable Pigweed Firmware Installation and Factory Recovery
  To make open-dlight safe for any open-source contributor to install and revert,
  both the Python CLI installer and the Chrome WebSerial installer must enforce
  verified 4 MiB factory flash backups before erasing or writing a single byte.

  Scenario: Aborting install when factory backup is missing or unverified
    Given an attached ESP32 target with MAC "00:11:22:33:44:55" and 4194304-byte flash
    When install is invoked without a verified backup bundle and backup readback fails
    Then zero flash erase or flash write operations are issued to the bootloader
    And the installer fails closed with BackupVerificationError

  Scenario: Executing full backup-before-flash install lifecycle
    Given a stock Google dLight providing 0x0701 DeviceInfo and 0x0714 PWM LUTs
    And an ESP32 bootloader connection returning a 4194304-byte factory flash image
    When the guided install workflow runs
    Then a ".dlight-backup.tar.gz" archive is written with flash.bin, usb_info.json, lut.json, and manifest.json
    And the archive is re-opened from disk to verify flash_size_bytes == 4194304 and SHA-256 integrity
    And only after verification succeeds are the partition table (0x008000) and Pigweed ota_0 (0x020000) written

  Scenario: Restoring stock Google factory firmware losslessly
    Given a verified ".dlight-backup.tar.gz" archive on disk
    When restore is invoked against the matching ESP32 MAC address
    Then the installer verifies the archive SHA-256 before writing
    And flashes the exact 4194304-byte factory image at offset 0x00000000
    And refuses to flash if the attached ESP32 MAC differs unless --force-mac-mismatch is passed

  Scenario: Screwdriver-free Dual-OTA update rejects invalid firmware images or missing consent
    Given a connected Google dLight reachable over USB 0x0741
    When usb-ota is invoked without explicit consent or with a non-ESP-IDF binary (missing 0xE9 magic)
    Then zero HTTP bytes are served and zero 0x0741 UPDATE frames are transmitted
    And the installer fails closed with BackupVerificationError

  Scenario: Self-reverting OtaRollbackGuard reverts unconfirmed ota_1 boots back to stock ota_0
    Given a newly booted Pigweed ota_1 firmware image in pending-verify state with a 60s deadline
    When 60000 milliseconds elapse without an explicit ConfirmOtaImage RPC
    Then OtaRollbackGuard triggers an automatic boot-partition rollback to stock ota_0 and reboots

  Scenario: Pure-HTTP Wi-Fi backup with immediate rollback to stock Google ota_0
    Given open_dlight_ged7 running in ota_1 before ESP32 UART GPIO pins are mapped
    When wifi-backup runs with --rollback-after-backup over HTTP port 3380
    Then the 4194304-byte flash image is saved and SHA-256 verified on disk without querying USB 0x55AA
    And POST /api/rollback immediately switches otadata back to stock Google ota_0 and reboots
