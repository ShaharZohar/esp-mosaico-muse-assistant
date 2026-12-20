# Application development

Read the owning component and its README before editing. Keep `main` as the
device composition root and `app_hello` portable between device and PC.

For Wi-Fi credentials and other user-provisioned shared configuration, default
to Vibe Mode's shared information through the public `mosaico_shared_get()` API.
Use `app_config_load_wifi()` for the saved `wifi_ssid` / `wifi_password` pair;
see `components/app_config/README.md` for errors and custom-key examples.
Applications must work with the public Tools components alone: never import
private Vibe Mode sources or read its private namespaces as a fallback.

Keep credentials out of source, sdkconfig defaults, logs and UI diagnostics.
Treat a missing key as unconfigured; an explicitly empty Wi-Fi password means
an open network. Preserve the UI and Recovery when shared configuration is
unavailable. Ask users to configure it in Vibe Mode. Do not erase NVS to recover
from a read failure, write back defaults or create a second persistent copy.
Clear temporary credential buffers after use. Store application-owned state
separately from shared configuration.

Hello World demonstrates reading configuration. Add connection lifecycle and
retry behavior in a device networking component when the application needs it;
use `WIFI_STORAGE_RAM` for credentials obtained from shared information. The PC
backend has no device NVS; supply explicit test values at the platform boundary
when adding host-side consumers.

Store files on the board NAND only through the BSP's `mosaico_nand_storage`
component: enable `CONFIG_MOSAICO_NAND_STORAGE_ENABLE`, mount `/nand` with
`mosaico_nand_storage_mount()` and resolve the component from the same BSP
checkout or revision as `esp-mosaico-bsp`. Its manifest selects the patched SPI
NAND, Dhara and LittleFS components; any other LittleFS use in the application
must take `joltwallet/littlefs` from that BSP revision. Vibe Mode shares this
volume. Do not mount `bsp_nand_flash_init_blockdev()` or registry
`spi_nand_flash`/`littlefs` yourself: LittleFS rejects a block count that
differs from its superblock, while the FTL capacity varies with Vibe Mode's
bad-block reserve and the bad-block estimate, so such mounts fail on valid
volumes. Call `mosaico_nand_storage_reclaim()` after committed changes once all
files are closed.

Never format NAND automatically, including through `format_if_mount_failed`.
When mounting fails, keep the UI and Recovery available. An application that
cannot run without NAND calls `iris_ota_support_enter_recovery()`; Vibe Mode then
explains the fault and formats only after the user confirms.

Declare CMake dependencies explicitly and run focused behavior checks. Device
operations use the consuming workspace's `mosaico.py`; preserve credentials,
identity and user data.
