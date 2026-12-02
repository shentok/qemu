// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! Mapping between [`Card`] and the `sd-card` migration stream.
//!
//! The VMState description (in the device crate) points into a
//! [`Legacy`] shadow, which is filled from the card before saving and
//! converted back, with validation, after loading.

use core::ffi::c_ulong;

use crate::{
    card::Card,
    regs::{ext_csd, ocr, rpmb, SDSC_MAX_CAPACITY},
    state::{BlockRun, ByteAddr, CardState, Rx, RxDst, StateId, Tx, TxSrc},
    status::CardStatus,
};

/// Shadow of the migrated `SDState` fields, laid out for VMState.
#[repr(C)]
#[derive(Debug)]
pub struct Legacy {
    pub state: i32,
    pub cid: [u8; 16],
    pub csd: [u8; 16],
    pub rca: u16,
    pub card_status: u32,
    /// `VMSTATE_PARTIAL_BUFFER(sd_status, SDState, 1)`
    pub sd_status: [u8; 1],
    pub vhs: u32,
    /// `VMSTATE_BITMAP` target; points into `wp_storage`.
    pub wp_group_bmap: *mut c_ulong,
    pub wp_group_bits: i32,
    pub blk_len: u32,
    pub multi_blk_cnt: u32,
    pub erase_start: u32,
    pub erase_end: u32,
    pub pwd: [u8; 16],
    pub pwd_len: u32,
    pub function_group: [u8; 6],
    pub current_cmd: u8,
    pub expecting_acmd: bool,
    pub blk_written: u32,
    pub data_start: u64,
    pub data_offset: u32,
    pub data: [u8; 512],

    // sd-card/ocr-state
    pub ocr: u32,
    // sd-card/ext_csd_modes-state
    pub ext_csd_rw: [u8; 192],
    // sd-card/rpmb-state; the integer fields of the frame are migrated as
    // host-order loads of its big-endian bytes.
    pub rpmb_result_key_mac: [u8; 32],
    pub rpmb_result_data: [u8; 256],
    pub rpmb_result_nonce: [u8; 16],
    pub rpmb_result_write_counter: u32,
    pub rpmb_result_address: u16,
    pub rpmb_result_block_count: u16,
    pub rpmb_result_result: u16,
    pub rpmb_result_req_resp: u16,
    pub rpmb_write_counter: u32,
    pub rpmb_key: [u8; 32],
    pub rpmb_key_set: u8,

    // sd-card/data-size and sd-card/data-cmd; the maximum value of each
    // marks its subsection as absent.
    pub data_size: u32,
    pub data_cmd: u8,

    wp_storage: Vec<c_ulong>,
}

impl Default for Legacy {
    fn default() -> Self {
        Legacy {
            state: 0,
            cid: [0; 16],
            csd: [0; 16],
            rca: 0,
            card_status: 0,
            sd_status: [0; 1],
            vhs: 0,
            wp_group_bmap: core::ptr::null_mut(),
            wp_group_bits: 0,
            blk_len: 0,
            multi_blk_cnt: 0,
            erase_start: 0,
            erase_end: 0,
            pwd: [0; 16],
            pwd_len: 0,
            function_group: [0; 6],
            current_cmd: 0,
            expecting_acmd: false,
            blk_written: 0,
            data_start: 0,
            data_offset: 0,
            data: [0; 512],
            ocr: 0,
            ext_csd_rw: [0; 192],
            rpmb_result_key_mac: [0; 32],
            rpmb_result_data: [0; 256],
            rpmb_result_nonce: [0; 16],
            rpmb_result_write_counter: 0,
            rpmb_result_address: 0,
            rpmb_result_block_count: 0,
            rpmb_result_result: 0,
            rpmb_result_req_resp: 0,
            rpmb_write_counter: 0,
            rpmb_key: [0; 32],
            rpmb_key_set: 0,
            data_size: 0,
            data_cmd: 0,
            wp_storage: Vec::new(),
        }
    }
}

fn ne16(b: &[u8]) -> u16 {
    u16::from_ne_bytes([b[0], b[1]])
}

fn ne32(b: &[u8]) -> u32 {
    u32::from_ne_bytes([b[0], b[1], b[2], b[3]])
}

/// Transfer size for streams without the data-size subsection.
fn data_size_for_cmd(card: &Card, cmd: u8, sending: bool) -> Option<u32> {
    Some(match (sending, cmd) {
        (true, 6 | 13 | 19) => 64,
        (true, 8) => 512,
        (true, 9 | 10) => 16,
        (true, 17) | (false, 24) => card.eff_blk_len(),
        (true, 22 | 30) => 4,
        (true, 51) => 8,
        (false, 26 | 27) => 16,
        (_, 56) | (false, 42) => card.blk_len,
        _ => return None,
    })
}

impl Legacy {
    /// Size the bitmap for `nbits` groups and point the VMState field at it.
    fn prepare_bitmap(&mut self, nbits: u32) {
        let words = (nbits as usize).div_ceil(c_ulong::BITS as usize);
        self.wp_storage.clear();
        self.wp_storage.resize(words, 0);
        self.wp_group_bits = nbits as i32;
        self.wp_group_bmap = self.wp_storage.as_mut_ptr();
    }

    /// Fill from the card, before saving (and before loading, so that
    /// fields absent from the stream keep the destination's values).
    pub fn save(&mut self, card: &Card) {
        let st = *card.state();
        self.state = i32::from(st.id() as i8);
        self.cid = card.cid;
        self.csd = card.csd;
        self.rca = card.rca;
        self.card_status = card.status.raw();
        self.sd_status = [card.sd_status[0]];
        self.vhs = card.vhs;

        self.prepare_bitmap(card.wp_groups.nbits());
        for (i, w) in card.wp_groups.words().iter().enumerate() {
            // c_ulong is 64 bits on every supported host.
            self.wp_storage[i] = *w as c_ulong;
        }

        self.blk_len = card.blk_len;
        self.erase_start = card.erase_start;
        self.erase_end = card.erase_end;
        self.pwd = card.pwd;
        self.pwd_len = card.pwd_len;
        self.function_group = card.function_group;
        self.expecting_acmd = card.app_cmd;
        self.blk_written = card.blk_written;
        self.data = card.buf;

        self.multi_blk_cnt = 0;
        self.data_start = 0;
        self.data_offset = 0;
        self.current_cmd = card.last_cmd;
        self.data_cmd = 0;
        self.data_size = 0;
        match st {
            CardState::Transfer { pending } => {
                self.multi_blk_cnt = pending.map_or(0, core::num::NonZeroU32::get);
            }
            CardState::Sending(Tx { cmd, off, src }) => {
                self.data_cmd = cmd;
                self.data_offset = off;
                match src {
                    TxSrc::Buf { len } => self.data_size = len,
                    TxSrc::Blocks(run) | TxSrc::Failed(run) => self.save_run(run),
                }
            }
            CardState::Receiving(Rx { cmd, off, dst }) => {
                self.data_cmd = cmd;
                self.data_offset = off;
                self.data_size = dst.len();
                match dst {
                    RxDst::Block { addr, .. } => self.data_start = addr.get(),
                    RxDst::Blocks(run) | RxDst::Discard(run) => self.save_run(run),
                    RxDst::Lock { .. } | RxDst::GenCmd { .. } | RxDst::Cid | RxDst::Csd => {}
                }
            }
            _ => {}
        }

        self.ocr = card.ocr;
        self.ext_csd_rw
            .copy_from_slice(&card.ext_csd[..ext_csd::MODES_LEN]);

        let r = &card.rpmb.result;
        self.rpmb_result_key_mac.copy_from_slice(&r[rpmb::KEY_MAC]);
        self.rpmb_result_data.copy_from_slice(&r[rpmb::DATA]);
        self.rpmb_result_nonce.copy_from_slice(&r[rpmb::NONCE]);
        self.rpmb_result_write_counter = ne32(&r[rpmb::WRITE_COUNTER]);
        self.rpmb_result_address = ne16(&r[rpmb::ADDRESS]);
        self.rpmb_result_block_count = ne16(&r[rpmb::BLOCK_COUNT]);
        self.rpmb_result_result = ne16(&r[rpmb::RESULT]);
        self.rpmb_result_req_resp = ne16(&r[rpmb::REQ_RESP]);
        self.rpmb_write_counter = card.rpmb.write_counter;
        self.rpmb_key = card.rpmb.key;
        self.rpmb_key_set = u8::from(card.rpmb.key_set);
    }

    fn save_run(&mut self, run: BlockRun) {
        self.data_start = run.addr.get();
        self.data_size = run.blk_len;
        self.multi_blk_cnt = run.left_count();
    }

    /// Whether the `sd-card/data-size` subsection is sent.
    pub fn data_size_needed(card: &Card) -> bool {
        matches!(
            card.state(),
            CardState::Sending(_) | CardState::Receiving(_)
        )
    }

    /// Whether the `sd-card/data-cmd` subsection is sent: only when the
    /// transfer does not belong to the last valid command, which is what a
    /// destination takes it for otherwise.
    pub fn data_cmd_needed(card: &Card) -> bool {
        match *card.state() {
            CardState::Sending(Tx { cmd, .. }) | CardState::Receiving(Rx { cmd, .. }) => {
                cmd != card.last_cmd
            }
            _ => false,
        }
    }

    /// Prepare for loading into `card`: fields absent from the stream keep
    /// the card's current values.
    pub fn pre_load(&mut self, card: &Card) {
        self.save(card);
        self.data_size = u32::MAX;
        self.data_cmd = u8::MAX;
        // If the OCR subsection is absent the card must be powered up; if
        // present, this is overwritten.
        if self.ocr & ocr::CARD_POWER_UP == 0 {
            self.ocr |= ocr::CARD_POWER_UP;
            if card.size > SDSC_MAX_CAPACITY {
                self.ocr |= ocr::CARD_CAPACITY;
            }
        }
    }

    /// Validate the loaded data and install it into `card`.  `card` is
    /// left untouched on error.
    pub fn load(&self, card: &mut Card) -> Result<(), &'static str> {
        let mut c = card.clone();

        if self.blk_len == 0 || self.blk_len > 512 {
            return Err("blk_len out of range");
        }
        if self.pwd_len > 16 {
            return Err("pwd_len out of range");
        }
        if self.wp_group_bits != c.wp_groups.nbits() as i32 {
            return Err("write-protect group count mismatch");
        }
        let id = StateId::from_i32(self.state).ok_or("invalid state")?;
        if matches!(id, StateId::WaitIrq | StateId::BusTest | StateId::Sleep) && !c.is_emmc() {
            return Err("eMMC state for an SD card");
        }

        c.ocr = self.ocr;
        c.cid = self.cid;
        c.csd = self.csd;
        c.rca = self.rca;
        c.status = CardStatus::from_raw(self.card_status);
        c.sd_status[0] = self.sd_status[0];
        c.vhs = self.vhs;
        for (i, w) in c.wp_groups.words_mut().iter_mut().enumerate() {
            *w = self.wp_storage[i] as u64;
        }
        c.blk_len = self.blk_len;
        c.erase_start = self.erase_start;
        c.erase_end = self.erase_end;
        c.pwd = self.pwd;
        c.pwd_len = self.pwd_len;
        c.function_group = self.function_group;
        c.app_cmd = self.expecting_acmd;
        c.blk_written = self.blk_written;
        c.buf = self.data;
        c.last_cmd = self.current_cmd;
        if c.is_emmc() {
            c.ext_csd[..ext_csd::MODES_LEN].copy_from_slice(&self.ext_csd_rw);
        }

        let r = &mut c.rpmb.result;
        r[rpmb::KEY_MAC].copy_from_slice(&self.rpmb_result_key_mac);
        r[rpmb::DATA].copy_from_slice(&self.rpmb_result_data);
        r[rpmb::NONCE].copy_from_slice(&self.rpmb_result_nonce);
        r[rpmb::WRITE_COUNTER].copy_from_slice(&self.rpmb_result_write_counter.to_ne_bytes());
        r[rpmb::ADDRESS].copy_from_slice(&self.rpmb_result_address.to_ne_bytes());
        r[rpmb::BLOCK_COUNT].copy_from_slice(&self.rpmb_result_block_count.to_ne_bytes());
        r[rpmb::RESULT].copy_from_slice(&self.rpmb_result_result.to_ne_bytes());
        r[rpmb::REQ_RESP].copy_from_slice(&self.rpmb_result_req_resp.to_ne_bytes());
        c.rpmb.write_counter = self.rpmb_write_counter;
        c.rpmb.key = self.rpmb_key;
        c.rpmb.key_set = self.rpmb_key_set != 0;

        let sending = id == StateId::SendingData;
        let cmd = if self.data_cmd == u8::MAX {
            self.current_cmd
        } else {
            self.data_cmd
        };
        let size = if self.data_size == u32::MAX {
            data_size_for_cmd(&c, cmd, sending).unwrap_or(512)
        } else {
            self.data_size
        };
        let off = self.data_offset;
        let blk_len = c.eff_blk_len();
        let start = ByteAddr::new(self.data_start);
        // An error stopping a block transfer is found again at the start of
        // the next block, where the transfer stands.
        let run = BlockRun {
            addr: start,
            blk_len,
            left: core::num::NonZeroU32::new(self.multi_blk_cnt),
        };
        if !matches!(cmd, 18 | 25) && (size == 0 || size > 512) {
            if matches!(id, StateId::SendingData | StateId::ReceivingData) {
                return Err("invalid transfer size");
            }
        }
        c.state = match id {
            StateId::SendingData => {
                let src = match cmd {
                    18 => TxSrc::Blocks(run),
                    6 | 8 | 9 | 10 | 13 | 17 | 19 | 22 | 30 | 51 | 56 => TxSrc::Buf { len: size },
                    _ => return Err("no data source for this command"),
                };
                CardState::Sending(Tx { cmd, off, src })
            }
            StateId::ReceivingData => {
                let dst = match cmd {
                    24 => RxDst::Block {
                        addr: start,
                        blk_len: size,
                        write_protected: c.wp_block(start),
                    },
                    25 => RxDst::Blocks(run),
                    26 => RxDst::Cid,
                    27 => RxDst::Csd,
                    42 => RxDst::Lock { len: size },
                    56 => RxDst::GenCmd { len: size },
                    _ => return Err("no data destination for this command"),
                };
                CardState::Receiving(Rx { cmd, off, dst })
            }
            StateId::Transfer => CardState::Transfer {
                pending: core::num::NonZeroU32::new(self.multi_blk_cnt),
            },
            id => CardState::simple(id).ok_or("invalid state")?,
        };

        c.check_invariants()?;
        *card = c;
        Ok(())
    }
}
