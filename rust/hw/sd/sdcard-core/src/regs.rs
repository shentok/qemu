// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Card registers: Card Status, OCR, SCR, CID, CSD and EXT_CSD.

/// Card Status register bits (SD Physical Layer spec, table 4-41).
pub mod csr {
    pub const AKE_SEQ_ERROR: u32 = 1 << 3;
    pub const APP_CMD: u32 = 1 << 5;
    pub const FX_EVENT: u32 = 1 << 6;
    pub const SWITCH_ERROR: u32 = 1 << 7;
    pub const READY_FOR_DATA: u32 = 1 << 8;
    pub const CURRENT_STATE_SHIFT: u32 = 9;
    pub const CURRENT_STATE: u32 = 0xf << CURRENT_STATE_SHIFT;
    pub const ERASE_RESET: u32 = 1 << 13;
    pub const CARD_ECC_DISABLED: u32 = 1 << 14;
    pub const WP_ERASE_SKIP: u32 = 1 << 15;
    pub const CSD_OVERWRITE: u32 = 1 << 16;
    pub const DEFERRED_RESPONSE: u32 = 1 << 17;
    pub const ERROR: u32 = 1 << 19;
    pub const CC_ERROR: u32 = 1 << 20;
    pub const CARD_ECC_FAILED: u32 = 1 << 21;
    pub const ILLEGAL_COMMAND: u32 = 1 << 22;
    pub const COM_CRC_ERROR: u32 = 1 << 23;
    pub const LOCK_UNLOCK_FAILED: u32 = 1 << 24;
    pub const CARD_IS_LOCKED: u32 = 1 << 25;
    pub const WP_VIOLATION: u32 = 1 << 26;
    pub const ERASE_PARAM: u32 = 1 << 27;
    pub const ERASE_SEQ_ERROR: u32 = 1 << 28;
    pub const BLOCK_LEN_ERROR: u32 = 1 << 29;
    pub const ADDRESS_ERROR: u32 = 1 << 30;
    pub const OUT_OF_RANGE: u32 = 1 << 31;

    /// Clear condition A: according to the card's current state.
    pub const CLASS_A: u32 = READY_FOR_DATA | CARD_ECC_DISABLED | CARD_IS_LOCKED;
    /// Clear condition B: always related to the previous command.
    pub const CLASS_B: u32 = CURRENT_STATE | ILLEGAL_COMMAND | COM_CRC_ERROR;
    /// Clear condition C: cleared by reading the status.
    pub const CLASS_C: u32 = AKE_SEQ_ERROR
        | APP_CMD
        | ERASE_RESET
        | WP_ERASE_SKIP
        | CSD_OVERWRITE
        | ERROR
        | CC_ERROR
        | CARD_ECC_FAILED
        | LOCK_UNLOCK_FAILED
        | WP_VIOLATION
        | ERASE_PARAM
        | ERASE_SEQ_ERROR
        | BLOCK_LEN_ERROR
        | ADDRESS_ERROR
        | OUT_OF_RANGE;

    #[inline]
    pub const fn bit(status: u32, mask: u32) -> u8 {
        (status & mask != 0) as u8
    }
}

/// Operation Conditions Register.
pub mod ocr {
    pub const VDD_VOLTAGE_WINDOW: u32 = 0x00ff_ffff;
    pub const VDD_VOLTAGE_WIN_HI: u32 = 0x00ff_ff00;
    pub const ACCEPT_SWITCH_1V8: u32 = 1 << 24;
    pub const UHS_II_CARD: u32 = 1 << 29;
    pub const CARD_CAPACITY: u32 = 1 << 30;
    pub const CARD_POWER_UP: u32 = 1 << 31;

    pub const ACMD41_ENQUIRY_MASK: u32 = 0x00ff_ffff;
    pub const ACMD41_R3_MASK: u32 =
        VDD_VOLTAGE_WIN_HI | ACCEPT_SWITCH_1V8 | UHS_II_CARD | CARD_CAPACITY | CARD_POWER_UP;

    /// Delay modelling the power-up after an enquiry ACMD41 (EDK2 workaround).
    pub const POWER_DELAY_NS: u64 = 500_000;
}

pub const SDSC_MAX_CAPACITY: u64 = 2 << 30;
pub const INVALID_ADDRESS: u32 = u32::MAX;

pub const HWBLOCK_SHIFT: u32 = 9; // 512 bytes
pub const SECTOR_SHIFT: u32 = 5; // 16 KiB
pub const WPGROUP_SHIFT: u32 = 7; // 2 MiB
pub const CMULT_SHIFT: u32 = 9;
pub const WPGROUP_SIZE: u64 = 1 << (HWBLOCK_SHIFT + SECTOR_SHIFT + WPGROUP_SHIFT);
pub const HWBLOCK_SIZE: u32 = 1 << HWBLOCK_SHIFT;

pub const SD_PHY_SPECV2_00: u8 = 2;
pub const SD_PHY_SPECV3_01: u8 = 3;

#[inline]
pub const fn addr_to_wpnum(addr: u64) -> u64 {
    addr >> (HWBLOCK_SHIFT + SECTOR_SHIFT + WPGROUP_SHIFT)
}

/// CRC7 as used by CID/CSD and command frames.
pub fn crc7(message: &[u8]) -> u8 {
    let mut shift_reg: u8 = 0;
    for &byte in message {
        for bit in (0..8).rev() {
            shift_reg <<= 1;
            if ((shift_reg >> 7) ^ ((byte >> bit) & 1)) != 0 {
                shift_reg ^= 0x89;
            }
        }
    }
    shift_reg
}

/// Writable bits of the CSD (CMD27 PROGRAM_CSD).
pub const CSD_RW_MASK: [u8; 16] = [
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfc, 0xfe,
];

/// CMD19 tuning block, Physical Layer Simplified Specification v3.01, table 4-2.
pub const TUNING_BLOCK_PATTERN4: [u8; 64] = [
    0xff, 0x0f, 0xff, 0x00, 0x0f, 0xfc, 0xc3, 0xcc, 0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
    0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb, 0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
    0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c, 0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
    0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff, 0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde,
];

const MID: u8 = 0xaa;
const OID: &[u8; 2] = b"XY";
const PNM: &[u8; 5] = b"QEMU!";
const PRV: u8 = 0x01;
const MDT_YR: u32 = 2006;
const MDT_MON: u32 = 2;

pub fn sd_cid() -> [u8; 16] {
    let mut cid = [0u8; 16];
    cid[0] = MID;
    cid[1] = OID[0];
    cid[2] = OID[1];
    cid[3..8].copy_from_slice(PNM);
    cid[8] = PRV;
    cid[9..13].copy_from_slice(&0xdead_beef_u32.to_be_bytes());
    cid[13] = ((MDT_YR - 2000) / 10) as u8;
    cid[14] = (((MDT_YR % 10) << 4) | MDT_MON) as u8;
    cid[15] = (crc7(&cid[..15]) << 1) | 1;
    cid
}

pub fn emmc_cid() -> [u8; 16] {
    let mut cid = [0u8; 16];
    cid[0] = MID;
    cid[1] = 0b01; // CBX: soldered BGA
    cid[2] = OID[0];
    cid[3..8].copy_from_slice(PNM);
    // The eMMC PNM is 6 characters wide: "QEMU!!".
    cid[8] = PNM[4];
    cid[9] = PRV;
    cid[10..14].copy_from_slice(&0xdead_beef_u32.to_be_bytes());
    cid[14] = ((MDT_MON << 4) | (MDT_YR - 1997)) as u8;
    cid[15] = (crc7(&cid[..15]) << 1) | 1;
    cid
}

pub fn sd_scr(spec_version: u8) -> [u8; 8] {
    let mut scr = [0u8; 8];
    scr[0] = 2; // SCR v1.0, spec version 2.00 or 3.0X
    scr[1] = (2 << 4) | 0b0101; // SDSC security 1.01, 1-bit and 4-bit bus
    if spec_version >= SD_PHY_SPECV3_01 {
        scr[2] |= 1 << 7; // spec version 3.0X
    }
    scr
}

pub fn sd_csd(size: u64) -> [u8; 16] {
    let mut csd = [0u8; 16];
    let mut hwblock_shift = HWBLOCK_SHIFT;
    let sectsize: u32 = (1 << (SECTOR_SHIFT + 1)) - 1;
    let wpsize: u32 = (1 << (WPGROUP_SHIFT + 1)) - 1;

    // To indicate a 2 GiB card, BLOCK_LEN shall be 1024 bytes.
    if size == SDSC_MAX_CAPACITY {
        hwblock_shift += 1;
    }
    let csize = ((size >> (CMULT_SHIFT + hwblock_shift)) as u32).wrapping_sub(1);

    if size <= SDSC_MAX_CAPACITY {
        csd[0] = 0x00;
        csd[1] = 0x26;
        csd[2] = 0x00;
        csd[3] = 0x32;
        csd[4] = 0x5f;
        csd[5] = 0x50 | hwblock_shift as u8;
        csd[6] = 0xe0 | ((csize >> 10) & 0x03) as u8;
        csd[7] = ((csize >> 2) & 0xff) as u8;
        csd[8] = 0x3f | ((csize << 6) & 0xc0) as u8;
        csd[9] = 0xfc | ((CMULT_SHIFT - 2) >> 1) as u8;
        csd[10] = 0x40 | (((CMULT_SHIFT - 2) << 7) & 0x80) as u8 | (sectsize >> 1) as u8;
        csd[11] = ((sectsize << 7) & 0x80) as u8 | wpsize as u8;
        csd[12] = 0x90 | (hwblock_shift >> 2) as u8;
        csd[13] = 0x20 | ((hwblock_shift << 6) & 0xc0) as u8;
        csd[14] = 0x00;
    } else {
        let size = (size / (512 * 1024)).wrapping_sub(1);
        csd[0] = 0x40;
        csd[1] = 0x0e;
        csd[2] = 0x00;
        csd[3] = 0x32;
        csd[4] = 0x5b;
        csd[5] = 0x59;
        csd[6] = 0x00;
        csd[7] = (size >> 16) as u8;
        csd[8] = (size >> 8) as u8;
        csd[9] = size as u8;
        csd[10] = 0x7f;
        csd[11] = 0x80;
        csd[12] = 0x0a;
        csd[13] = 0x40;
        csd[14] = 0x00;
    }
    csd[15] = (crc7(&csd[..15]) << 1) | 1;
    csd
}

/// eMMC CSD.  Returns the CSD and whether the card uses block addressing.
pub fn emmc_csd(size: u64) -> ([u8; 16], bool) {
    let mut csd = [0u8; 16];
    let hwblock_shift = HWBLOCK_SHIFT;
    let sectsize: u32 = (1 << (SECTOR_SHIFT + 1)) - 1;
    let wpsize: u32 = (1 << (WPGROUP_SHIFT + 1)) - 1;
    let mut high_capacity = false;

    csd[0] = (3 << 6) | (4 << 2); // spec v4.3 with EXT_CSD
    csd[1] = (1 << 3) | 6; // asynchronous data access time: 1ms
    csd[2] = 0x00;
    csd[3] = (1 << 3) | 3; // maximum bus clock frequency: 100MHz
    csd[4] = 0x0f;
    if size <= 2 << 30 {
        // use 1k blocks
        let csize1k = ((size >> (CMULT_SHIFT + 10)) as u32).wrapping_sub(1);
        csd[5] = 0x5a;
        csd[6] = 0x80 | ((csize1k >> 10) & 0xf) as u8;
        csd[7] = ((csize1k >> 2) & 0xff) as u8;
    } else {
        // >= 2GB: size stored in EXT_CSD, block addressing
        csd[5] = 0x59;
        csd[6] = 0x8f;
        csd[7] = 0xff;
        high_capacity = true;
    }
    csd[8] = 0xff;
    csd[9] = 0xfc | ((CMULT_SHIFT - 2) >> 1) as u8;
    csd[10] = 0x40 | (((CMULT_SHIFT - 2) << 7) & 0x80) as u8 | (sectsize >> 1) as u8;
    csd[11] = ((sectsize << 7) & 0x80) as u8 | wpsize as u8;
    csd[12] = 0x90 | (hwblock_shift >> 2) as u8;
    csd[13] = 0x20 | ((hwblock_shift << 6) & 0xc0) as u8;
    csd[14] = 0x00;
    csd[15] = (crc7(&csd[..15]) << 1) | 1;
    (csd, high_capacity)
}

/// EXT_CSD byte offsets used by the model.
pub mod ext_csd {
    pub const MODES_LEN: usize = 192;

    pub const PART_CONFIG: usize = 179;
    pub const REV: usize = 192;
    pub const STRUCTURE: usize = 194;
    pub const CARD_TYPE: usize = 196;
    pub const SEC_CNT: usize = 212;
    pub const S_A_TIMEOUT: usize = 217;
    pub const S_C_VCCQ: usize = 219;
    pub const S_C_VCC: usize = 220;
    pub const HC_WP_GRP_SIZE: usize = 221;
    pub const REL_WR_SEC_C: usize = 222;
    pub const ERASE_TIMEOUT_MULT: usize = 223;
    pub const HC_ERASE_GRP_SIZE: usize = 224;
    pub const ACC_SIZE: usize = 225;
    pub const BOOT_MULT: usize = 226;
    pub const BOOT_INFO: usize = 228;
    pub const RPMB_MULT: usize = 168;
    pub const PARTITION_SUPPORT: usize = 160;
    pub const S_CMD_SET: usize = 504;

    pub const PART_CONFIG_ACC_MASK: u8 = 0x7;
    pub const PART_CONFIG_ACC_DEFAULT: u8 = 0x0;
    pub const PART_CONFIG_ACC_BOOT1: u8 = 0x1;
    pub const PART_CONFIG_ACC_BOOT2: u8 = 0x2;
    pub const PART_CONFIG_ACC_RPMB: u8 = 0x3;

    pub fn build(
        size: u64,
        boot_part_size: u64,
        rpmb_part_size: u64,
        boot_config: u8,
    ) -> [u8; 512] {
        let mut e = [0u8; 512];
        let sectcount = (size >> super::HWBLOCK_SHIFT) as u32;

        // Properties segment (RO)
        e[S_CMD_SET] = 0b1;
        e[BOOT_INFO] = 0x0;
        e[BOOT_MULT] = (boot_part_size / (128 * 1024)) as u8;
        e[ACC_SIZE] = 0x1;
        e[HC_ERASE_GRP_SIZE] = 0x01;
        e[ERASE_TIMEOUT_MULT] = 0x01;
        e[REL_WR_SEC_C] = 0x1;
        e[HC_WP_GRP_SIZE] = 0x01;
        e[S_C_VCC] = 0x01;
        e[S_C_VCCQ] = 0x01;
        e[S_A_TIMEOUT] = 0x01;
        e[SEC_CNT..SEC_CNT + 4].copy_from_slice(&sectcount.to_le_bytes());
        e[205..=210].fill(0x46); // min read/write performance
        e[CARD_TYPE] = 0b11;
        e[STRUCTURE] = 2;
        e[REV] = 5;
        e[RPMB_MULT] = (rpmb_part_size / (128 * 1024)) as u8;
        e[PARTITION_SUPPORT] = 0b111;

        // Modes segment (RW)
        e[PART_CONFIG] = boot_config;
        e
    }
}

/// RPMB data frame layout (JEDEC 84-A43, 512 bytes, big-endian fields).
pub mod rpmb {
    use core::ops::Range;

    pub const STUFF: Range<usize> = 0..196;
    pub const KEY_MAC: Range<usize> = 196..228;
    pub const DATA: Range<usize> = 228..484;
    pub const NONCE: Range<usize> = 484..500;
    pub const WRITE_COUNTER: Range<usize> = 500..504;
    pub const ADDRESS: Range<usize> = 504..506;
    pub const BLOCK_COUNT: Range<usize> = 506..508;
    pub const RESULT: Range<usize> = 508..510;
    pub const REQ_RESP: Range<usize> = 510..512;

    pub const KEY_MAC_LEN: usize = 32;
    pub const DATA_LEN: u64 = 256;
    /// Bytes covered by the MAC: from `data` to the end of the frame.
    pub const HASH_LEN: usize = 284;

    pub const REQ_PROGRAM_AUTH_KEY: u16 = 1;
    pub const REQ_READ_WRITE_COUNTER: u16 = 2;
    pub const REQ_AUTH_DATA_WRITE: u16 = 3;
    pub const REQ_AUTH_DATA_READ: u16 = 4;
    pub const REQ_READ_RESULT: u16 = 5;

    pub const fn resp(req: u16) -> u16 {
        req << 8
    }

    pub const RESULT_OK: u16 = 0;
    pub const RESULT_GENERAL_FAILURE: u16 = 1;
    pub const RESULT_AUTH_FAILURE: u16 = 2;
    pub const RESULT_COUNTER_FAILURE: u16 = 3;
    pub const RESULT_WRITE_FAILURE: u16 = 5;
    pub const RESULT_READ_FAILURE: u16 = 6;
    pub const RESULT_NO_AUTH_KEY: u16 = 7;
    pub const RESULT_COUNTER_EXPIRED: u16 = 0x80;

    #[inline]
    pub fn be16(f: &[u8; 512], r: Range<usize>) -> u16 {
        u16::from_be_bytes([f[r.start], f[r.start + 1]])
    }
    #[inline]
    pub fn set_be16(f: &mut [u8; 512], r: Range<usize>, v: u16) {
        f[r].copy_from_slice(&v.to_be_bytes());
    }
    #[inline]
    pub fn be32(f: &[u8; 512], r: Range<usize>) -> u32 {
        u32::from_be_bytes(f[r].try_into().unwrap())
    }
    #[inline]
    pub fn set_be32(f: &mut [u8; 512], r: Range<usize>, v: u32) {
        f[r].copy_from_slice(&v.to_be_bytes());
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cid_crc_is_valid() {
        let cid = sd_cid();
        assert_eq!(cid[15] & 1, 1);
        assert_eq!(cid[15] >> 1, crc7(&cid[..15]));
        assert_eq!(&cid[3..8], b"QEMU!");
    }

    #[test]
    fn csd_capacity_encoding() {
        // 1 GiB SDSC
        let csd = sd_csd(1 << 30);
        assert_eq!(csd[0], 0x00);
        // 4 GiB SDHC: C_SIZE = size / 512KiB - 1
        let csd = sd_csd(4 << 30);
        assert_eq!(csd[0], 0x40);
        let c_size = (u32::from(csd[7]) << 16) | (u32::from(csd[8]) << 8) | u32::from(csd[9]);
        assert_eq!(u64::from(c_size), (4u64 << 30) / (512 * 1024) - 1);
    }
}
