# Firmware drop-in directory

The 88W8897 firmware images are **not** redistributed with MarvellAirPort: they
are Marvell/NXP vendor binaries with their own licence terms. Obtain them from
the vendor package for your hardware and place them here. `firmware/*.bin` is
git-ignored.

| File | Chip revision | Where the revision comes from |
|---|---|---|
| `pcie8897_uapsta.bin` | B0, chip rev `0x1200` | `0x0C58`, written `0x80C00000` first, then read |
| `pcie8897_uapsta_a0.bin` | A0, chip rev `0x1100` | same |

The driver picks the name at runtime (`mwifiex_pcie_get_fw_name`, `pcie.c`);
it never guesses by date or size.

## Image structure (verified against the shipping B0 image)

Measured on the 723,540-byte `pcie8897_uapsta.bin`, by walking it with
`mv_fwinfo` and independently with a byte-level parser:

```
  offset        record                       payload     bytes
       0        CMD_1  @ 0xA0000000          512         528   (x503 records,
       0        ...                                     -> 254592 payload)
  262640        CMD_6, length 0              -            16   segment separator
  262656        CMD_1  @ 0x00000000          512           ...
  723524        CMD_4, length 0              -            16   end of download
  723540        end of file
```

Totals: 1382 records (1380 payload records plus the two zero-length markers),
701,428 payload bytes, and `payload + 1382 * 16 == 723540` exactly — there is no
padding or slack at the end. Two properties matter for the driver:

* The image begins with `CMD_1`, so the Wi-Fi payload offset is **0** and the
  whole file is streamed to the card: 723,540 bytes = **2827** transfers of
  256 bytes.

Measured on the shipping B0 image: 1380 payload records (503 before the `CMD_6`
separator, 877 after it), 701,428 payload bytes, and `701428 + 1382*16 = 723540`
— the chain lands exactly on EOF. The `crc` field of every one of those 1380
records was compared against zlib's CRC-32 of the corresponding payload: **zero
matches**, which is why nothing in this project validates it. It is carried in
the block header because the format has the field, not because its meaning is
known.
* Every record is a 16-byte header (`dnld_cmd`, `base_addr`, `data_length`,
  `crc`) followed immediately by its payload. There is no `seq_num` word in
  this image, even though `struct mwifiex_fw_data` in `fw.h` declares one; the
  reference driver streams the file without parsing it, which is why that
  difference is invisible there. `include/marvell/mv_fw.h` documents the
  measured layout.

## What is validated

Structurally only: every record header must fit, declared lengths must stay
inside the buffer, commands must be one of `CMD_1/4/5/6/7`, and the chain must
consume the file exactly without stopping early. There is no CRC, signature or
size check, because the reference driver performs none — the boot helper
reports CRC errors itself (`len & 1`) and the host only retries. Adding a
host-side gate here would reject images the hardware accepts.

`tools/fw_inspect` prints the record chain, the segment boundaries and the
derived payload offset without a card attached:

```sh
./build/mv_fwinfo firmware/pcie8897_uapsta.bin
```

`tests/test_fw_real.c` runs the same walk inside the test suite when the image
is present, and reports that it was skipped when it is not.

## If the file is missing

The driver fails its probe with a logged error and the interface never
attaches. It does not fall back to a placeholder image and does not claim to
be loaded.

The kext links the image as a **strong** symbol (a weak declaration is refused
by kmutil, see docs 7.5.3), so there is nothing to link without a file here. A
machine that cannot have the vendor image, CI above all, passes
`--allow-fw-stub` (or `MV_ALLOW_FW_STUB=1`) to `scripts/build-kext.sh`: that
links a zero-length array instead, which keeps the sources compiling and linking
while making `firmwareImage()` return NULL. Such a bundle loads but cannot bring
the card up; `scripts/check-kext.sh` reports it as a stub and
`scripts/一键安装.command` refuses to install it.

CI does not carry the image either: the kext job downloads
`mrvl/pcie8897_uapsta.bin` from linux-firmware (which ships it under
`LICENCE.Marvell`) and accepts it only if its SHA-256 is
`cf4f51f41bd7ef4d7fe65fb76b8a2a0897bc70a0742bc4aea13d93b03fffd03a`, the
723,540-byte image whose record layout `include/marvell/mv_fw.h` documents. A
failed download or a changed upstream falls back to the stub, and the artifact
is then named `MarvellAirPort-kext-nofirmware`. Set the repository variable
`MV_FW_URL` to point CI at your own copy; the hash is not enforced then.
