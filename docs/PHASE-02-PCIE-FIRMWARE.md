# Phase 2 — PCIe bring-up and firmware download

Scope of this phase: get from "PCI device present" to "firmware running and
servicing commands". Implemented in `src/core/mv_fw.c`, `src/core/mv_fwdl.c`,
`src/core/mv_pcie.c`; tested in `tests/test_fw.c` and `tests/test_fwdl.c`.

## Device

| Property | Value | Source |
|---|---|---|
| Vendor:Device | `11ab:2b38` (88W8897) | `pcie.h` |
| Sibling IDs handled | `0x2b30` (8766P), `0x2b42` (8997) | `pcie.h` |
| Chip revision | `0x1100` = A0, `0x1200` = B0, read from `0x0C58` after writing `0x80C00000` | `pcie.c`, `mwifiex_pcie_get_fw_name` |
| BAR0 | mapped by the reference driver, never dereferenced | `pcie.c` |
| BAR2 | the entire register file | `pcie.c` |
| DMA | 32-bit addressable only | `pcie.c` |
| Interrupts | one vector (INTx or a single MSI), no MSI-X | `pcie.c` |

Firmware files: `pcie8897_uapsta.bin` for B0, `pcie8897_uapsta_a0.bin` for A0.
The blob header is not authenticated — only the record chain is validated.

## Image structure, measured on the shipping image

The layout in `include/marvell/mv_fw.h` was not taken from `struct
mwifiex_fw_data`; the shipping 723,540-byte `pcie8897_uapsta.bin` was walked
record by record and the measured shape is:

```
offset 0        CMD_1 @ 0xA0000000, then 502 more CMD_1 records (base steps by
                payload-4), 254,592 payload bytes total
offset 262,640  CMD_6, data_length 0        segment separator (second CPU image)
offset 262,656  CMD_1 @ 0x00000000 .. 877 records, 446,836 payload bytes
offset 723,524  CMD_4, data_length 0        end-of-download marker
offset 723,540  end of file
```

1382 records (1380 payload + 2 markers), 701,428 payload bytes, and
`701,428 + 1382 * 16 = 723,540` exactly — the chain covers the file with no
padding. Records are a 16-byte header followed immediately by their payload;
there is **no `seq_num` word**, even though the reference struct declares one
(the reference streams the file without parsing records, so it never notices).
Because the file begins with `CMD_1`, the Wi-Fi payload offset is 0 and the
whole image is streamed: 2827 transfers of 256 bytes.

## Register map (`include/marvell/mv_pcie.h`)

| Offset | mnemonic | Use |
|---|---|---|
| `0xC10` / `0xC14` | CMD_ADDR_LO / HI | 64-bit address the boot helper or CMDRSP uses |
| `0xC18` | CPU_INT_EVENT | doorbell from host to firmware |
| `0xC1C` | CPU_INT_STATUS | firmware's acknowledgement state |
| `0xC30` | HOST_INT_STATUS | interrupt causes; acknowledged by writing the inverse mask |
| `0xC34` | HOST_INT_MASK | per-source interrupt enable |
| `0xC3C` | HOST_INT_STATUS_MASK | masked status used during download |
| `0xC40` | CMD_SIZE | download block length request / CMDRSP length |
| `0xC44` | FW_STATUS | `0xFEDCBA00` once firmware is running |
| `0xCD0` / `0xCD4` | CMDRSP_ADDR_LO / HI | command-response buffer address |
| `0xCE8` / `0xCEC` | EVT_RDPTR / EVT_WRPTR | event ring pointers |
| `0xCF0` | DRV_RDY | driver-ready cookie |
| `0xCF4` | FLR_SCRATCH | `0xFEDCBABA` when a combo image needs header stripping |
| `0xC05C` | TX_WRPTR / RX_RDPTR | shared register: TX pointer OR'd with RX wrap bits |
| `0xC08C` | TX_RDPTR / RX_WRPTR | the mirror direction |

Doorbell bits: `0x01`, `0x02` (download), `0x04`, `0x08`, `0x20`; host
interrupt bits: `0`, `1` (command response), `2` (event), `4`.

## Download protocol as implemented

0. Before touching the helper, mirror `mwifiex_dnld_fw()`: mask host
   interrupts, publish the driver-ready cookie (`0xCF0 ← 0xFEDCBA00`) and read
   `FW_STATUS` once. If it already equals `0xFEDCBA00` the firmware is running
   and the download is skipped. A nonzero status means another function
   (normally Bluetooth) owns the download; this driver waits for that firmware
   instead of racing it.
1. Disable host interrupts (`0xC34 ← 0`) and compute the Wi-Fi payload offset
   with `mv_fw_wifi_offset()` (a CMD1 image starts at 0; the linked image is
   Wi-Fi-only, so the FLR/combo scratch path is not exercised).
2. Loop:
   * poll `0xC40` up to 100 times, 10 µs apart, until the helper publishes a
     length; a published `0` means "download complete";
   * `len & 1` is a CRC-error report: retry the *same* block, at most twice,
     then fail with `MV_EIO`;
   * otherwise clamp to the bytes remaining, pad up to a 256-byte multiple,
     publish the address in `0xC10`/`0xC14` and the length in `0xC40`, ring
     `0xC18 ← 0x02`, then poll `0xC1C` until the doorbell bit clears
     (`MV_ETIMEDOUT` after the retry budget);
   * advance by the unpadded length.
3. Readiness: `0xC3C ← 0x0F`, `0xCF0 ← 0xFEDCBA00`, poll `0xC44` for
   `0xFEDCBA00` (~150 tries, 100 ms apart). Only after the cookie is seen,
   unmask the firmware's interrupt sources (`0xC34 ← 0x0F`, the step Linux
   calls `enable_int`); `mv_fw_download()` leaves `0xC34` at zero while the
   boot helper owns the card.

Every one of those numbers is a constant in `mv_fwdl.h` (`mv_fwdl_params_t`),
so the retry budgets are tunable per device revision without touching logic.

## Ring geometry and pointer arithmetic

| Ring | Entries | Descriptor | Pointer field | Rollover bit |
|---|---|---|---|---|
| TX | 32 | PFU, 20 bytes | `0xC05C` low half | `BIT(26)` |
| RX | 32 | PFU, 20 bytes | `0xC05C` high half | `BIT(10)` |
| Event | 8 | 12-byte `{paddr, len, flags}` | `0xCE8`/`0xCEC` | `BIT(7)` |

The pointer register is shared: a TX update must preserve the RX wrap bits and
vice versa (`mv_tx_ptr_encode(rx_rdptr)` / `mv_rx_ptr_encode(tx_wrptr)`). The
initial write pointer is index 0 **with the rollover bit set** — the rollover
bit doubles as a full/empty discriminator, which is why "advance" is
"`+= 1<<16`, and when the index reaches the ring size, toggle the rollover
bit" rather than a plain modulo.

## What is verified, and how

`tests/test_fwdl.c` contains a **simulated 8897 boot helper**: a register array
plus host-visible memory that advertises lengths in `0xC40`, checks that the
host wrote `round_up(len,256)` bytes to the right address, compares the bytes
against the expected image, decodes the doorbell, and can inject faults (CRC
failure at transfer *n*, permanent CRC failure, doorbell never acknowledged).

Covered:

* a single 1020-byte payload,
* a 5020-byte payload requiring three transfers,
* an injected CRC failure → retried once, no data corruption, 4 transfers,
* permanent CRC failure → `MV_EIO` with the card untouched,
* doorbell stall → `MV_ETIMEDOUT`,
* readiness handshake succeeding after N polls and timing out otherwise,
* combo versus Wi-Fi-only images, truncated and overflowing block chains
  (`tests/test_fw.c`).

Not covered, because it needs the card: real PCIe config-space effects, the
ASPM/`PCI_VENDOR_ID` workaround's actual effect, DMA coherency, interrupt
delivery, and the true timing of the helper's requests.

## Remaining work in this phase

1. `src/kext/` glue: `IOPCIDevice` open, BAR2 mapping, `mv_hw_ops`
   implementation over a mapped `IOMemoryDescriptor`, DMA buffers from
   `IODMACommand`/`IOMapper`, and the interrupt handler.
2. Reset path: PCI FLR plus the D3cold power cycle of the device and its
   upstream bridge before a re-download (mwifiex `mwifiex_pcie_reset`).
3. Hardware run: capture the firmware's first published lengths and compare
   against the simulated helper's behaviour; log everything at debug level.
