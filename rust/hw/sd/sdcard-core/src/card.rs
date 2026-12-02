// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

//! The card: command dispatch, command handlers and the DAT-line data path.
//!
//! Every change of [`Card::state`] goes through [`Card::goto`], which
//! traces it and (in debug builds) re-checks the card's invariants.

use core::{cmp::min, ffi::CStr, num::NonZeroU32};

use crate::{
    host::{Host, Log, Trace},
    proto::{CmdSpec, Kind, Op, Proto},
    regs::{self, csr, ext_csd, ocr, rpmb},
    state::{BlockRun, ByteAddr, CardState, Rx, RxDst, StateId, Tx, TxSrc},
    status::{CardStatus, StatusSnapshot},
};

/// Response types.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Rsp {
    /// No response.
    R0,
    /// Normal response.
    R1,
    /// Normal response with busy.
    R1b,
    /// SPI status.
    SpiR2,
    /// CID register.
    R2I,
    /// CSD register.
    R2S,
    /// OCR register.
    R3,
    /// Published RCA.
    R6,
    /// Operating voltage.
    R7,
    Illegal,
}

impl Rsp {
    pub const fn name(self) -> &'static CStr {
        match self {
            Rsp::R0 => c"RESP#0 (no response)",
            Rsp::R1 | Rsp::R1b => c"RESP#1 (normal cmd)",
            Rsp::SpiR2 => c"RESP#2 (STATUS reg)",
            Rsp::R2I => c"RESP#2 (CID reg)",
            Rsp::R2S => c"RESP#2 (CSD reg)",
            Rsp::R3 => c"RESP#3 (OCR reg)",
            Rsp::R6 => c"RESP#6 (RCA)",
            Rsp::R7 => c"RESP#7 (operating voltage)",
            Rsp::Illegal => c"ILLEGAL RESP",
        }
    }
}

/// Write-protect group bitmap (SDSC only).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct WpGroups {
    nbits: u32,
    words: Vec<u64>,
}

impl WpGroups {
    pub fn new(nbits: u32) -> Self {
        WpGroups {
            nbits,
            words: vec![0; nbits.div_ceil(64) as usize],
        }
    }
    #[inline]
    pub const fn nbits(&self) -> u32 {
        self.nbits
    }
    #[inline]
    pub fn words(&self) -> &[u64] {
        &self.words
    }
    #[inline]
    pub fn words_mut(&mut self) -> &mut [u64] {
        &mut self.words
    }
    #[inline]
    pub fn test(&self, n: u64) -> bool {
        debug_assert!(n < u64::from(self.nbits));
        self.words
            .get((n / 64) as usize)
            .is_some_and(|w| w & (1 << (n % 64)) != 0)
    }
    #[inline]
    pub fn set(&mut self, n: u64, v: bool) {
        assert!(n < u64::from(self.nbits));
        let w = &mut self.words[(n / 64) as usize];
        if v {
            *w |= 1 << (n % 64);
        } else {
            *w &= !(1 << (n % 64));
        }
    }
    pub fn clear(&mut self) {
        self.words.fill(0);
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Rpmb {
    pub write_counter: u32,
    pub key: [u8; 32],
    pub key_set: bool,
    /// The result register, an [`rpmb`] data frame.
    pub result: [u8; 512],
}

impl Default for Rpmb {
    fn default() -> Self {
        Rpmb {
            write_counter: 0,
            key: [0; 32],
            key_set: false,
            result: [0; 512],
        }
    }
}

/// Static configuration, from the device properties.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Config {
    pub kind: Kind,
    pub spec_version: u8,
    pub boot_part_size: u64,
    pub rpmb_part_size: u64,
    pub boot_config: u8,
}

#[derive(Clone, Debug)]
pub struct Card {
    pub(crate) cfg: Config,
    pub(crate) proto: &'static Proto,

    // Registers
    pub(crate) ocr: u32,
    pub(crate) scr: [u8; 8],
    pub(crate) cid: [u8; 16],
    pub(crate) csd: [u8; 16],
    pub(crate) rca: u16,
    pub(crate) status: CardStatus,
    pub(crate) sd_status: [u8; 64],
    pub(crate) ext_csd: [u8; 512],

    /// The protocol state.  Only [`Card::goto`] assigns it.
    pub(crate) state: CardState,

    /// CMD55 was accepted: the next command is an application command.
    /// (This is not the APP_CMD status bit.)
    pub(crate) app_cmd: bool,

    pub(crate) vhs: u32,
    pub(crate) wp_switch: bool,
    pub(crate) wp_groups: WpGroups,
    pub(crate) size: u64,
    pub(crate) blk_len: u32,
    pub(crate) erase_start: u32,
    pub(crate) erase_end: u32,
    pub(crate) pwd: [u8; 16],
    pub(crate) pwd_len: u32,
    pub(crate) function_group: [u8; 6],
    pub(crate) blk_written: u32,
    /// Last successfully executed command (`SDState.current_cmd`); kept
    /// for the migration stream only, the data path does not use it.
    pub(crate) last_cmd: u8,
    pub(crate) last_cmd_name: &'static CStr,
    pub(crate) buf: [u8; 512],
    pub(crate) rpmb: Rpmb,
    pub(crate) dat_lines: u8,
    pub(crate) cmd_line: bool,
}

/// Bytes a multiple block transfer (CMD18, CMD25) moves per call.
const BLOCK_RUN_STEP: usize = 1;

/// Commands accepted while the card is locked (besides class 0 and 7).
#[inline]
fn valid_while_locked(spec: &CmdSpec, cmd: u8, app_cmd: bool) -> bool {
    if app_cmd {
        return cmd == 41 || cmd == 42;
    }
    if cmd == 16 || cmd == 55 {
        return true;
    }
    spec.exists() && (spec.class == 0 || spec.class == 7)
}

impl Card {
    pub fn new(cfg: Config) -> Card {
        Card {
            cfg,
            proto: cfg.kind.proto(),
            ocr: 0,
            scr: [0; 8],
            cid: [0; 16],
            csd: [0; 16],
            rca: 0,
            status: CardStatus::from_raw(0),
            sd_status: [0; 64],
            ext_csd: [0; 512],
            state: CardState::Idle,
            app_cmd: false,
            vhs: 0,
            wp_switch: false,
            wp_groups: WpGroups::default(),
            size: 0,
            blk_len: 512,
            erase_start: regs::INVALID_ADDRESS,
            erase_end: regs::INVALID_ADDRESS,
            pwd: [0; 16],
            pwd_len: 0,
            function_group: [0; 6],
            blk_written: 0,
            last_cmd: 0,
            last_cmd_name: c"UNSET",
            buf: [0; 512],
            rpmb: Rpmb::default(),
            dat_lines: 0xf,
            cmd_line: true,
        }
    }

    #[inline]
    pub const fn state(&self) -> &CardState {
        &self.state
    }

    #[inline]
    pub const fn config(&self) -> &Config {
        &self.cfg
    }

    #[inline]
    pub const fn dat_lines(&self) -> u8 {
        self.dat_lines
    }

    #[inline]
    pub const fn cmd_line(&self) -> bool {
        self.cmd_line
    }

    /// State of the write protect switch.
    #[inline]
    pub const fn wp_switch(&self) -> bool {
        self.wp_switch
    }

    /// Install the RPMB authentication key (the `auth-key` property).
    pub fn set_rpmb_key(&mut self, key: [u8; 32]) {
        self.rpmb.key = key;
        self.rpmb.key_set = true;
    }

    #[inline]
    pub const fn is_spi(&self) -> bool {
        matches!(self.cfg.kind, Kind::Spi)
    }

    #[inline]
    pub const fn is_emmc(&self) -> bool {
        matches!(self.cfg.kind, Kind::Emmc)
    }

    #[inline]
    pub const fn powered_up(&self) -> bool {
        self.ocr & ocr::CARD_POWER_UP != 0
    }

    #[inline]
    pub const fn high_capacity(&self) -> bool {
        self.ocr & ocr::CARD_CAPACITY != 0
    }

    #[inline]
    pub const fn locked(&self) -> bool {
        self.status.locked()
    }

    /// Effective block length (`sd_blk_len`).
    #[inline]
    pub const fn eff_blk_len(&self) -> u32 {
        if self.high_capacity() {
            regs::HWBLOCK_SIZE
        } else {
            self.blk_len
        }
    }

    #[inline]
    pub const fn receive_ready(&self) -> bool {
        matches!(self.state, CardState::Receiving(_))
    }

    #[inline]
    pub const fn data_ready(&self) -> bool {
        matches!(self.state, CardState::Sending(_))
    }

    // ------------------------------------------------------------------
    // State machine core
    // ------------------------------------------------------------------

    /// The single place where the state changes.
    #[inline]
    pub(crate) fn goto<H: Host>(&mut self, h: &mut H, next: CardState, cmd: u8) {
        let from = self.state.id();
        let to = next.id();
        self.state = next;
        if from != to {
            h.trace(Trace::Transition {
                from: from.name(),
                to: to.name(),
                cmd,
            });
        }
        #[cfg(debug_assertions)]
        if let Err(e) = self.check_invariants() {
            panic!("sdcard: invariant violated after {from:?} -> {to:?} (CMD{cmd}): {e}");
        }
    }

    /// Consistency rules between the state and the rest of the card.
    pub fn check_invariants(&self) -> Result<(), &'static str> {
        if self.blk_len == 0 || self.blk_len > 512 {
            return Err("block length out of range");
        }
        if self.pwd_len > 16 {
            return Err("password too long");
        }
        match self.state {
            CardState::Sending(Tx { off, src, .. }) => match src {
                TxSrc::Buf { len } => {
                    if len == 0 || len > 512 || off >= len {
                        return Err("send buffer bounds");
                    }
                }
                TxSrc::Blocks(run) | TxSrc::Failed(run) => {
                    if run.blk_len == 0 || run.blk_len > 512 || off >= run.blk_len {
                        return Err("send block bounds");
                    }
                    if self.locked() {
                        return Err("block read while locked");
                    }
                }
            },
            CardState::Receiving(Rx { off, dst, .. }) => {
                let len = dst.len();
                if len == 0 || len > 512 || off >= len {
                    return Err("receive buffer bounds");
                }
                if matches!(dst, RxDst::Block { .. } | RxDst::Blocks(_)) && self.locked() {
                    return Err("block write while locked");
                }
            }
            _ => {}
        }
        Ok(())
    }

    fn log_wrong_state<H: Host>(&self, h: &mut H, cmd: u8) -> Rsp {
        h.log(
            Log::GuestError,
            format_args!(
                "{}: CMD{} in a wrong state: {} (spec v{})\n",
                self.proto.name.to_str().unwrap_or("?"),
                cmd,
                self.state.id().name().to_str().unwrap_or("?"),
                self.cfg.spec_version
            ),
        );
        Rsp::Illegal
    }

    // ------------------------------------------------------------------
    // Command path
    // ------------------------------------------------------------------

    /// Process a command and build its response.  Returns the response
    /// length (`SDCardClass::do_command`).
    pub fn do_command<H: Host>(&mut self, h: &mut H, cmd: u8, arg: u32, resp: &mut [u8]) -> usize {
        if !h.inserted() {
            return 0;
        }
        let (cmd, rsp) = self.process(h, cmd, arg);
        let len = self.respond(rsp, resp);
        h.trace(Trace::Response {
            name: rsp.name(),
            len,
        });
        if rsp != Rsp::Illegal {
            // Clear the "clear on valid command" status bits now that any
            // response has been sent.
            self.status.clear_valid_command();
            self.last_cmd = cmd;
        } else {
            self.last_cmd = 0;
        }
        len
    }

    fn process<H: Host>(&mut self, h: &mut H, cmd: u8, arg: u32) -> (u8, Rsp) {
        if self.state.id() == StateId::Inactive {
            return (cmd, Rsp::Illegal);
        }
        let cmd = if cmd >= 64 {
            h.log(
                Log::GuestError,
                format_args!("SD: incorrect command 0x{cmd:02x}\n"),
            );
            cmd & 0x3f
        } else {
            cmd
        };

        // A sleeping eMMC only reacts to CMD0 and CMD5 (SLEEP/AWAKE).
        if self.state.id() == StateId::Sleep && cmd != 0 && !(self.is_emmc() && cmd == 5) {
            h.log(Log::GuestError, format_args!("SD: Card is sleeping\n"));
            return (cmd, Rsp::R0);
        }

        if self.locked() {
            let table = if self.app_cmd {
                &self.proto.acmd
            } else {
                &self.proto.cmd
            };
            if !valid_while_locked(&table[usize::from(cmd)], cmd, self.app_cmd) {
                self.status.set(csr::ILLEGAL_COMMAND);
                self.app_cmd = false;
                h.log(Log::GuestError, format_args!("SD: Card is locked\n"));
                return (cmd, Rsp::Illegal);
            }
        }

        let last_state = self.state.id();
        let rsp = if self.app_cmd {
            self.app_cmd = false;
            self.app_command(h, cmd, arg)
        } else {
            self.normal_command(h, cmd, arg)
        };

        if rsp == Rsp::Illegal {
            self.status.set(csr::ILLEGAL_COMMAND);
        } else {
            // Valid command: update the 'state before command' bits now so
            // they appear in R1 responses.
            self.status.set_current_state(last_state);
        }
        (cmd, rsp)
    }

    fn normal_command<H: Host>(&mut self, h: &mut H, cmd: u8, arg: u32) -> Rsp {
        let spec = &self.proto.cmd[usize::from(cmd)];
        self.last_cmd_name = spec.name;
        // CMD55 precedes an ACMD, so it is not traced; there is no ACMD55.
        if cmd != 55 || self.app_cmd {
            let id = self.state.id();
            h.trace(Trace::NormalCommand {
                proto: self.proto.name,
                name: spec.name,
                cmd,
                arg,
                mode: id.mode().name(),
                state: id.name(),
            });
        }

        // Not interpreting this as an app command.
        self.status.clear(csr::APP_CMD);

        // CMD23 must be immediately followed by CMD18 or CMD25.
        if let CardState::Transfer { pending: Some(_) } = self.state {
            if cmd != 18 && cmd != 25 {
                self.goto(h, CardState::TRANSFER, cmd);
            }
        }

        // Only Standard Capacity cards support class 6 commands.
        if spec.class == 6 && self.high_capacity() {
            return Rsp::Illegal;
        }

        if !spec.exists() {
            h.log(Log::GuestError, format_args!("SD: Unknown CMD{cmd}\n"));
            return Rsp::Illegal;
        }
        if !spec.allowed.contains(self.state.id()) {
            return self.log_wrong_state(h, cmd);
        }
        self.exec(h, spec.op, cmd, arg)
    }

    fn app_command<H: Host>(&mut self, h: &mut H, cmd: u8, arg: u32) -> Rsp {
        let spec = &self.proto.acmd[usize::from(cmd)];
        self.last_cmd_name = if spec.exists() {
            spec.name
        } else {
            c"UNKNOWN_ACMD"
        };
        let id = self.state.id();
        h.trace(Trace::AppCommand {
            proto: self.proto.name,
            name: self.last_cmd_name,
            cmd,
            arg,
            mode: id.mode().name(),
            state: id.name(),
        });
        self.status.set(csr::APP_CMD);

        if spec.exists() {
            if !spec.allowed.contains(id) {
                return self.log_wrong_state(h, cmd);
            }
            return self.exec(h, spec.op, cmd, arg);
        }
        match cmd {
            // Reserved for SD security applications.
            18 | 25 | 26 | 38 | 43..=49 => {
                h.log(
                    Log::Unimp,
                    format_args!("SD: CMD{cmd} Security not implemented\n"),
                );
                Rsp::Illegal
            }
            // Fall back to the standard commands.
            _ => self.normal_command(h, cmd, arg),
        }
    }

    #[inline]
    fn rca_matches(&self, arg: u32) -> bool {
        (arg >> 16) as u16 == self.rca
    }

    /// Decode an address argument: a block number on high capacity
    /// cards, a byte address otherwise.
    #[inline]
    fn decode_addr(&self, arg: u32) -> ByteAddr {
        ByteAddr::new(if self.high_capacity() {
            u64::from(arg) << regs::HWBLOCK_SHIFT
        } else {
            u64::from(arg)
        })
    }

    fn req_address<H: Host>(&self, h: &mut H, arg: u32) -> ByteAddr {
        let addr = self.decode_addr(arg);
        h.trace(Trace::ReqAddr {
            arg,
            addr: addr.get(),
        });
        addr
    }

    fn address_in_range<H: Host>(
        &mut self,
        h: &mut H,
        desc: &str,
        addr: ByteAddr,
        len: u32,
    ) -> bool {
        let addr = addr.get();
        if addr.saturating_add(u64::from(len)) > self.size {
            h.log(
                Log::GuestError,
                format_args!("{desc} offset {addr} > card {} [%{len}]\n", self.size),
            );
            self.status.set(csr::ADDRESS_ERROR);
            return false;
        }
        true
    }

    #[inline]
    fn wp_addr(&self, addr: ByteAddr) -> bool {
        self.wp_groups.test(addr.wpnum())
    }

    /// Whether writes to the block at `addr` are write protected.
    #[inline]
    pub fn wp_block(&self, addr: ByteAddr) -> bool {
        (self.size <= regs::SDSC_MAX_CAPACITY && self.wp_addr(addr)) || self.csd[14] & 0x30 != 0
    }

    fn send_buf<H: Host>(&mut self, h: &mut H, cmd: u8, data: Option<&[u8]>, len: u32) -> Rsp {
        if let Some(d) = data {
            self.buf[..d.len()].copy_from_slice(d);
        }
        let tx = Tx {
            cmd,
            off: 0,
            src: TxSrc::Buf { len },
        };
        self.goto(h, CardState::Sending(tx), cmd);
        Rsp::R1
    }

    fn receive<H: Host>(&mut self, h: &mut H, cmd: u8, dst: RxDst) -> Rsp {
        self.goto(h, CardState::Receiving(Rx { cmd, off: 0, dst }), cmd);
        Rsp::R1
    }

    /// Run a command whose table guard has already been checked.
    fn exec<H: Host>(&mut self, h: &mut H, op: Op, cmd: u8, arg: u32) -> Rsp {
        match op {
            Op::None => unreachable!(),
            Op::Optional => {
                h.log(
                    Log::Unimp,
                    format_args!(
                        "{}: Optional CMD{cmd} not implemented\n",
                        self.proto.name.to_str().unwrap_or("?")
                    ),
                );
                Rsp::Illegal
            }
            Op::Unimplemented => {
                h.log(
                    Log::Unimp,
                    format_args!(
                        "{}: CMD{cmd} not implemented\n",
                        self.proto.name.to_str().unwrap_or("?")
                    ),
                );
                Rsp::Illegal
            }

            // CMD0
            Op::GoIdle => {
                if self.state.id() == StateId::Sleep && arg != 0 && arg != 0xf0f0_f0f0 {
                    return Rsp::R0;
                }
                self.reset(h);
                if self.is_spi() {
                    Rsp::R1
                } else {
                    Rsp::R0
                }
            }
            // CMD1, ACMD41
            Op::SendOpCond => {
                // On the first ACMD41 since reset, decide whether to power
                // up.  A non-enquiry ACMD41 powers up immediately; an
                // enquiry arms a timer modelling the power-up delay.  This
                // works around EDK2, which sends an enquiry and then
                // assumes the card is ready as soon as it sees the
                // power-up bit.
                if !self.powered_up() {
                    if arg & ocr::ACMD41_ENQUIRY_MASK != 0 {
                        h.power_timer_cancel();
                        self.ocr_powerup(h);
                    } else {
                        h.trace(Trace::InquiryCmd41);
                        if !h.power_timer_pending() {
                            let deadline = h.now_ns() + ocr::POWER_DELAY_NS;
                            h.power_timer_arm(deadline);
                        }
                    }
                }
                if self.is_spi() {
                    self.goto(h, CardState::Ready, cmd);
                    Rsp::R1
                } else {
                    if self.ocr & arg & ocr::VDD_VOLTAGE_WINDOW != 0 {
                        self.goto(h, CardState::Ready, cmd);
                    }
                    Rsp::R3
                }
            }
            // CMD2
            Op::AllSendCid => {
                self.goto(h, CardState::Identification, cmd);
                Rsp::R2I
            }
            // CMD3 (SD)
            Op::SendRelativeAddr => {
                self.goto(h, CardState::Standby, cmd);
                let rca = h.random_u16();
                self.set_rca(h, rca);
                Rsp::R6
            }
            // CMD3 (eMMC)
            Op::EmmcSetRelativeAddr => {
                self.goto(h, CardState::Standby, cmd);
                self.set_rca(h, (arg >> 16) as u16);
                Rsp::R1
            }
            // CMD5 (eMMC)
            Op::EmmcSleepAwake => {
                let do_sleep = arg & (1 << 15) != 0;
                match self.state.id() {
                    StateId::Sleep if !do_sleep => self.goto(h, CardState::Standby, cmd),
                    StateId::Standby if do_sleep => self.goto(h, CardState::Sleep, cmd),
                    _ => {}
                }
                Rsp::R1b
            }
            // CMD6 (SD)
            Op::SwitchFunction => {
                self.function_switch(arg);
                self.send_buf(h, cmd, None, 64)
            }
            // CMD6 (eMMC)
            Op::EmmcSwitch => {
                self.emmc_function_switch(h, arg);
                Rsp::R1b
            }
            // CMD7
            Op::DeSelectCard => {
                let same = self.rca_matches(arg);
                match (self.state.id(), same) {
                    (StateId::Standby, false) | (StateId::Disconnect, false) => Rsp::R0,
                    (StateId::Standby, true) => {
                        self.goto(h, CardState::TRANSFER, cmd);
                        Rsp::R1b
                    }
                    (StateId::Transfer | StateId::SendingData, false) => {
                        self.goto(h, CardState::Standby, cmd);
                        Rsp::R1b
                    }
                    (StateId::Disconnect, true) => {
                        self.goto(h, CardState::Programming, cmd);
                        Rsp::R1b
                    }
                    (StateId::Programming, false) => {
                        self.goto(h, CardState::Disconnect, cmd);
                        Rsp::R1b
                    }
                    _ => self.log_wrong_state(h, cmd),
                }
            }
            // CMD8 (SD)
            Op::SendIfCond => {
                self.vhs = 0;
                // No response if not exactly one VHS bit is set.
                if !(arg & !0xff).is_power_of_two() {
                    return if self.is_spi() { Rsp::R7 } else { Rsp::R0 };
                }
                self.vhs = arg;
                Rsp::R7
            }
            // CMD8 (eMMC)
            Op::EmmcSendExtCsd => {
                let _ = self.req_address(h, arg);
                let ext_csd = self.ext_csd;
                self.send_buf(h, cmd, Some(&ext_csd), 512)
            }
            // CMD9/CMD10 (SPI): CSD/CID are returned on the DAT lines.
            Op::SpiSendCsd | Op::SpiSendCid => {
                let reg = if op == Op::SpiSendCsd {
                    self.csd
                } else {
                    self.cid
                };
                self.send_buf(h, cmd, Some(&reg), 16)
            }
            // CMD9
            Op::SendCsd => {
                if self.rca_matches(arg) {
                    Rsp::R2S
                } else {
                    Rsp::R0
                }
            }
            // CMD10
            Op::SendCid => {
                if self.rca_matches(arg) {
                    Rsp::R2I
                } else {
                    Rsp::R0
                }
            }
            // CMD12
            Op::StopTransmission => {
                let rsp = if self.state.id() == StateId::SendingData {
                    Rsp::R1b
                } else {
                    Rsp::R1
                };
                self.goto(h, CardState::TRANSFER, cmd);
                rsp
            }
            // CMD13
            Op::SendStatus => {
                if self.is_spi() {
                    Rsp::SpiR2
                } else if self.rca_matches(arg) {
                    Rsp::R1
                } else {
                    Rsp::R0
                }
            }
            // CMD15
            Op::GoInactive => {
                if self.rca_matches(arg) {
                    self.goto(h, CardState::Inactive, cmd);
                }
                Rsp::R0
            }
            // CMD16
            Op::SetBlockLen => {
                if arg == 0 || arg > regs::HWBLOCK_SIZE {
                    self.status.set(csr::BLOCK_LEN_ERROR);
                } else {
                    h.trace(Trace::SetBlockLen(arg as u16));
                    self.blk_len = arg;
                }
                Rsp::R1
            }
            // CMD17
            Op::ReadSingleBlock => {
                let blk_len = self.eff_blk_len();
                let addr = self.req_address(h, arg);
                if !self.address_in_range(h, "READ_SINGLE_BLOCK", addr, blk_len) {
                    return Rsp::R1;
                }
                self.blk_read(h, addr, blk_len);
                self.send_buf(h, cmd, None, blk_len)
            }
            // CMD18
            Op::ReadMultipleBlock => {
                let blk_len = self.eff_blk_len();
                let addr = self.req_address(h, arg);
                if !self.address_in_range(h, "READ_BLOCK", addr, blk_len) {
                    return Rsp::R1;
                }
                let CardState::Transfer { pending } = self.state else {
                    unreachable!("CMD18 is only accepted in transfer state");
                };
                let tx = Tx {
                    cmd,
                    off: 0,
                    src: TxSrc::Blocks(BlockRun {
                        addr,
                        blk_len,
                        left: pending,
                    }),
                };
                self.goto(h, CardState::Sending(tx), cmd);
                Rsp::R1
            }
            // CMD19
            Op::SendTuningBlock => {
                if self.cfg.spec_version < regs::SD_PHY_SPECV3_01 {
                    return self.unknown_for_spec(h, cmd);
                }
                self.send_buf(h, cmd, Some(&regs::TUNING_BLOCK_PATTERN4), 64)
            }
            // CMD23
            Op::SetBlockCount => {
                if self.cfg.spec_version < regs::SD_PHY_SPECV3_01 {
                    return self.unknown_for_spec(h, cmd);
                }
                let count = if self.is_emmc() { arg & 0xffff } else { arg };
                h.trace(Trace::SetBlockCount(count));
                let pending = NonZeroU32::new(count);
                self.goto(h, CardState::Transfer { pending }, cmd);
                Rsp::R1
            }
            // CMD24
            Op::WriteSingleBlock => {
                let blk_len = self.eff_blk_len();
                let addr = self.req_address(h, arg);
                if !self.address_in_range(h, "WRITE_SINGLE_BLOCK", addr, blk_len) {
                    return Rsp::R1;
                }
                // Write protection is reported now and the data dropped.
                let write_protected = self.wp_block(addr);
                if write_protected {
                    self.status.set(csr::WP_VIOLATION);
                }
                self.blk_written = 0;
                self.receive(
                    h,
                    cmd,
                    RxDst::Block {
                        addr,
                        blk_len,
                        write_protected,
                    },
                )
            }
            // CMD25
            Op::WriteMultipleBlock => {
                let blk_len = self.eff_blk_len();
                let addr = self.req_address(h, arg);
                if !self.address_in_range(h, "WRITE_BLOCK", addr, blk_len) {
                    return Rsp::R1;
                }
                self.blk_written = 0;
                // Reported now, enforced for each block at data time.
                if self.wp_block(addr) {
                    self.status.set(csr::WP_VIOLATION);
                }
                let CardState::Transfer { pending } = self.state else {
                    unreachable!("CMD25 is only accepted in transfer state");
                };
                self.receive(
                    h,
                    cmd,
                    RxDst::Blocks(BlockRun {
                        addr,
                        blk_len,
                        left: pending,
                    }),
                )
            }
            // CMD26 (eMMC)
            Op::EmmcProgramCid => self.receive(h, cmd, RxDst::Cid),
            // CMD27
            Op::ProgramCsd => self.receive(h, cmd, RxDst::Csd),
            // CMD28, CMD29
            Op::SetWriteProt | Op::ClrWriteProt => {
                if self.size > regs::SDSC_MAX_CAPACITY {
                    return Rsp::Illegal;
                }
                let set = op == Op::SetWriteProt;
                let addr = self.req_address(h, arg);
                let desc = if set {
                    "SET_WRITE_PROT"
                } else {
                    "CLR_WRITE_PROT"
                };
                if !self.address_in_range(h, desc, addr, 1) {
                    return Rsp::R1b;
                }
                self.wp_groups.set(addr.wpnum(), set);
                Rsp::R1
            }
            // CMD30
            Op::SendWriteProt => {
                if self.size > regs::SDSC_MAX_CAPACITY {
                    return Rsp::Illegal;
                }
                let addr = self.req_address(h, arg);
                if !self.address_in_range(h, "SEND_WRITE_PROT", addr, self.blk_len) {
                    return Rsp::R1;
                }
                let bits = self.wpbits(addr);
                // Host byte order.
                self.send_buf(h, cmd, Some(&bits.to_ne_bytes()), 4)
            }
            // CMD32 (SD), CMD35 (eMMC)
            Op::EraseStart => {
                self.erase_start = arg;
                Rsp::R1
            }
            // CMD33 (SD), CMD36 (eMMC)
            Op::EraseEnd => {
                self.erase_end = arg;
                Rsp::R1
            }
            // CMD38
            Op::Erase => {
                if self.csd[14] & 0x30 != 0 {
                    self.status.set(csr::WP_VIOLATION);
                } else {
                    self.erase(h);
                }
                Rsp::R1b
            }
            // CMD42
            Op::LockUnlock => {
                // The lock data block is blk_len bytes long (CMD16).
                let len = self.blk_len;
                self.receive(h, cmd, RxDst::Lock { len })
            }
            // CMD55
            Op::AppCmd => {
                if self.state.id() == StateId::Idle && !self.is_spi() && arg >> 16 != 0 {
                    h.log(
                        Log::GuestError,
                        format_args!("SD: illegal RCA 0x{:04x} for APP_CMD\n", arg >> 16),
                    );
                }
                if !self.is_spi() && !self.rca_matches(arg) {
                    return Rsp::R0;
                }
                self.app_cmd = true;
                self.status.set(csr::APP_CMD);
                Rsp::R1
            }
            // CMD56: vendor specific, read-as-zero / writes-ignored.
            Op::GenCmd => {
                let len = self.blk_len;
                if arg & 1 != 0 {
                    self.buf.fill(0);
                    self.send_buf(h, cmd, None, len)
                } else {
                    self.receive(h, cmd, RxDst::GenCmd { len })
                }
            }
            // CMD58 (SPI)
            Op::SpiReadOcr => Rsp::R3,
            // CMD59 (SPI)
            Op::SpiCrcOnOff => Rsp::R1,
            // ACMD6
            Op::AcmdSetBusWidth => {
                self.sd_status[0] = (self.sd_status[0] & 0x3f) | (((arg & 0x03) as u8) << 6);
                Rsp::R1
            }
            // ACMD13
            Op::AcmdSdStatus => {
                let sd_status = self.sd_status;
                self.send_buf(h, cmd, Some(&sd_status), 64);
                if self.is_spi() {
                    Rsp::SpiR2
                } else {
                    Rsp::R1
                }
            }
            // ACMD22: host byte order.
            Op::AcmdSendNumWrBlocks => {
                let n = self.blk_written.to_ne_bytes();
                self.send_buf(h, cmd, Some(&n), 4)
            }
            // ACMD23
            Op::AcmdSetWrBlkEraseCount => Rsp::R1,
            // ACMD42: bringing in the 50KOhm pull-up resistor... Done.
            Op::AcmdSetClrCardDetect => Rsp::R1,
            // ACMD51
            Op::AcmdSendScr => {
                let scr = self.scr;
                self.send_buf(h, cmd, Some(&scr), 8)
            }
        }
    }

    fn unknown_for_spec<H: Host>(&self, h: &mut H, cmd: u8) -> Rsp {
        h.log(
            Log::GuestError,
            format_args!(
                "{}: Unknown CMD{cmd} for spec v{}\n",
                self.proto.name.to_str().unwrap_or("?"),
                self.cfg.spec_version
            ),
        );
        Rsp::Illegal
    }

    fn set_rca<H: Host>(&mut self, h: &mut H, rca: u16) {
        h.trace(Trace::SetRca(rca));
        self.rca = rca;
    }

    // ------------------------------------------------------------------
    // Responses
    // ------------------------------------------------------------------

    fn response_size(&self, rsp: Rsp) -> usize {
        let spi = self.is_spi();
        match rsp {
            Rsp::R1 | Rsp::R1b => {
                if spi {
                    1
                } else {
                    4
                }
            }
            Rsp::SpiR2 => 2,
            Rsp::R2I | Rsp::R2S => 16,
            Rsp::R3 | Rsp::R7 => {
                if spi {
                    5
                } else {
                    4
                }
            }
            Rsp::R6 => 4,
            Rsp::R0 | Rsp::Illegal => usize::from(spi),
        }
    }

    /// Encode R1 into `resp`, taking the status.  Returns the status as
    /// it was before its clear-on-read bits were cleared.
    fn r1(&mut self, resp: &mut [u8]) -> StatusSnapshot {
        let st = self.status.take();
        if self.is_spi() {
            resp[0] = u8::from(self.state.id() == StateId::Idle)
                | st.bit(csr::ERASE_RESET) << 1
                | st.bit(csr::ILLEGAL_COMMAND) << 2
                | st.bit(csr::COM_CRC_ERROR) << 3
                | st.bit(csr::ERASE_SEQ_ERROR) << 4
                | st.bit(csr::ADDRESS_ERROR) << 5
                | st.bit(csr::BLOCK_LEN_ERROR) << 6;
        } else {
            resp[..4].copy_from_slice(&st.raw().to_be_bytes());
        }
        st
    }

    fn respond(&mut self, rsp: Rsp, resp: &mut [u8]) -> usize {
        let len = self.response_size(rsp);
        assert!(len <= resp.len(), "response buffer too small");
        match rsp {
            Rsp::R1 | Rsp::R1b => {
                let _ = self.r1(resp);
            }
            Rsp::SpiR2 => {
                let st = self.r1(resp);
                resp[1] = st.bit(csr::CARD_IS_LOCKED)
                    | st.bit(csr::LOCK_UNLOCK_FAILED | csr::WP_ERASE_SKIP) << 1
                    | st.bit(csr::ERROR) << 2
                    | st.bit(csr::CC_ERROR) << 3
                    | st.bit(csr::CARD_ECC_FAILED) << 4
                    | st.bit(csr::WP_VIOLATION) << 5
                    | st.bit(csr::ERASE_PARAM) << 6
                    | st.bit(csr::OUT_OF_RANGE) << 7;
            }
            Rsp::R2I => resp[..16].copy_from_slice(&self.cid),
            Rsp::R2S => resp[..16].copy_from_slice(&self.csd),
            Rsp::R3 | Rsp::R7 => {
                let mut o = 0;
                if self.is_spi() {
                    let _ = self.r1(resp);
                    o = 1;
                }
                let v = if rsp == Rsp::R3 {
                    self.ocr & ocr::ACMD41_R3_MASK
                } else {
                    self.vhs
                };
                resp[o..o + 4].copy_from_slice(&v.to_be_bytes());
            }
            Rsp::R6 => {
                let st = self.status.take_r6().raw();
                let status = ((st >> 8) & 0xc000) | ((st >> 6) & 0x2000) | (st & 0x1fff);
                resp[0..2].copy_from_slice(&self.rca.to_be_bytes());
                resp[2..4].copy_from_slice(&(status as u16).to_be_bytes());
            }
            Rsp::R0 | Rsp::Illegal => {
                if self.is_spi() {
                    let _ = self.r1(resp);
                    resp[0] |= 1 << 2; // ILLEGAL_COMMAND
                }
            }
        }
        len
    }

    // ------------------------------------------------------------------
    // Reset and power-up
    // ------------------------------------------------------------------

    pub fn ocr_powerup<H: Host>(&mut self, h: &mut H) {
        h.trace(Trace::PowerUp);
        self.ocr |= ocr::CARD_POWER_UP;
        if self.size > regs::SDSC_MAX_CAPACITY {
            self.ocr |= ocr::CARD_CAPACITY;
        }
    }

    /// The OCR power-up timer fired.
    pub fn power_timer_expired<H: Host>(&mut self, h: &mut H) {
        if !self.powered_up() {
            self.ocr_powerup(h);
        }
    }

    pub fn set_cid(&mut self) {
        self.cid = if self.is_emmc() {
            regs::emmc_cid()
        } else {
            regs::sd_cid()
        };
    }

    pub fn set_csd(&mut self, size: u64) {
        if self.is_emmc() {
            let (csd, hc) = regs::emmc_csd(size);
            self.csd = csd;
            if hc {
                self.ocr |= ocr::CARD_CAPACITY;
            }
            self.ext_csd = ext_csd::build(
                size,
                self.cfg.boot_part_size,
                self.cfg.rpmb_part_size,
                self.cfg.boot_config,
            );
        } else {
            self.csd = regs::sd_csd(size);
        }
    }

    pub fn reset<H: Host>(&mut self, h: &mut H) {
        h.trace(Trace::Reset);
        let mut size = h.sectors() << regs::HWBLOCK_SHIFT;
        if self.is_emmc() {
            size = size.saturating_sub(self.cfg.boot_part_size * 2 + self.cfg.rpmb_part_size);
        }
        let wp_bits = regs::addr_to_wpnum(size) + 1;

        self.goto(h, CardState::Idle, 0);

        self.rca = if self.is_emmc() { 0x0001 } else { 0x0000 };
        self.size = size;
        // All voltages OK.
        self.ocr = ocr::VDD_VOLTAGE_WIN_HI;
        // A power-up pending from an enquiry ACMD41 is cancelled.
        h.power_timer_cancel();
        if self.is_spi() {
            // There is no power-up sequence in SPI mode.
            self.ocr_powerup(h);
        }
        self.scr = regs::sd_scr(self.cfg.spec_version);
        self.set_cid();
        self.set_csd(size);
        self.status = CardStatus::RESET;
        self.sd_status = [0; 64];

        self.wp_switch = h.read_only();
        self.wp_groups = WpGroups::new(u32::try_from(wp_bits).unwrap_or(u32::MAX));
        self.function_group = [0; 6];
        self.erase_start = regs::INVALID_ADDRESS;
        self.erase_end = regs::INVALID_ADDRESS;
        self.blk_len = 512;
        self.pwd_len = 0;
        self.app_cmd = false;
        self.dat_lines = 0xf;
        self.cmd_line = true;
    }

    pub fn set_voltage<H: Host>(&self, h: &mut H, millivolts: u16) {
        h.trace(Trace::SetVoltage(millivolts));
        if !(2001..=3600).contains(&millivolts) {
            h.log(
                Log::GuestError,
                format_args!(
                    "SD card voltage not supported: {:.3}V",
                    f32::from(millivolts) / 1000.0
                ),
            );
        }
    }

    // ------------------------------------------------------------------
    // Storage
    // ------------------------------------------------------------------

    /// Offset of the selected eMMC partition in the image, which is laid
    /// out as `[boot1][boot2][rpmb][user]`.
    pub fn part_offset(&self) -> u64 {
        if !self.is_emmc() {
            return 0;
        }
        let boot = self.cfg.boot_part_size;
        match self.ext_csd[ext_csd::PART_CONFIG] & ext_csd::PART_CONFIG_ACC_MASK {
            ext_csd::PART_CONFIG_ACC_BOOT1 => 0,
            ext_csd::PART_CONFIG_ACC_BOOT2 => boot,
            ext_csd::PART_CONFIG_ACC_RPMB => boot * 2,
            // User area; general purpose partitions are not modelled.
            _ => boot * 2 + self.cfg.rpmb_part_size,
        }
    }

    #[inline]
    fn rpmb_selected(&self) -> bool {
        self.ext_csd[ext_csd::PART_CONFIG] & ext_csd::PART_CONFIG_ACC_MASK
            == ext_csd::PART_CONFIG_ACC_RPMB
    }

    fn blk_read<H: Host>(&mut self, h: &mut H, addr: ByteAddr, len: u32) {
        h.trace(Trace::ReadBlock {
            addr: addr.get(),
            len,
        });
        let off = addr.get() + self.part_offset();
        if h.read(off, &mut self.buf[..len as usize]).is_err() {
            h.log(
                Log::HostError,
                format_args!("sd_blk_read: read error on host side"),
            );
        }
    }

    fn blk_write<H: Host>(&mut self, h: &mut H, addr: ByteAddr, len: u32) {
        h.trace(Trace::WriteBlock {
            addr: addr.get(),
            len,
        });
        let off = addr.get() + self.part_offset();
        if h.write(off, &self.buf[..len as usize]).is_err() {
            h.log(
                Log::HostError,
                format_args!("sd_blk_write: write error on host side"),
            );
        }
    }

    fn erase<H: Host>(&mut self, h: &mut H) {
        h.trace(Trace::Erase {
            first: self.erase_start,
            last: self.erase_end,
        });
        let start = core::mem::replace(&mut self.erase_start, regs::INVALID_ADDRESS);
        let end = core::mem::replace(&mut self.erase_end, regs::INVALID_ADDRESS);
        if start == regs::INVALID_ADDRESS || end == regs::INVALID_ADDRESS {
            self.status.set(csr::ERASE_SEQ_ERROR);
            return;
        }
        // High capacity: erase units are 512-byte blocks.
        let (start, end) = (self.decode_addr(start), self.decode_addr(end));
        if start.get() > self.size || end.get() > self.size {
            self.status.set(csr::OUT_OF_RANGE);
            return;
        }
        self.csd[14] |= 0x40;

        const ERASED: [u8; 512] = [0xff; 512];
        let sdsc = !self.high_capacity();
        let part = self.part_offset();
        let mut addr = start;
        while addr <= end {
            // Only SDSC cards support write protect groups.
            if sdsc && self.wp_addr(addr) {
                self.status.set(csr::WP_ERASE_SKIP);
            } else {
                h.trace(Trace::WriteBlock {
                    addr: addr.get(),
                    len: 512,
                });
                if h.write(addr.get() + part, &ERASED).is_err() {
                    h.log(
                        Log::HostError,
                        format_args!("sd_blk_write: write error on host side"),
                    );
                }
            }
            addr = addr.add(512);
        }
    }

    fn wpbits(&self, addr: ByteAddr) -> u32 {
        let mut addr = addr.get();
        let mut wpnum = regs::addr_to_wpnum(addr);
        let mut ret = 0;
        for i in 0..32 {
            // Groups beyond the end of the card read as 0.
            if addr < self.size {
                assert!(wpnum < u64::from(self.wp_groups.nbits()));
                if self.wp_groups.test(wpnum) {
                    ret |= 1 << i;
                }
            }
            wpnum += 1;
            addr += regs::WPGROUP_SIZE;
        }
        ret
    }

    fn function_switch(&mut self, arg: u32) {
        let mode = arg & 0x8000_0000 != 0;
        let d = &mut self.buf;
        d[..14].copy_from_slice(&[
            0x00, 0x01, // maximum current consumption
            0x80, 0x01, // supported group 6 functions
            0x80, 0x01, // group 5
            0x80, 0x01, // group 4
            0x80, 0x01, // group 3
            0x80, 0x43, // group 2
            0x80, 0x03, // group 1
        ]);
        d[14..17].fill(0);
        for i in 0..6 {
            let new_func = ((arg >> (i * 4)) & 0x0f) as u8;
            if mode && new_func != 0x0f {
                self.function_group[i] = new_func;
            }
            d[16 - (i >> 1)] |= new_func << ((i % 2) * 4);
        }
        d[17..64].fill(0);
    }

    fn emmc_function_switch<H: Host>(&mut self, h: &mut H, arg: u32) {
        let access = (arg >> 24) & 3;
        let index = ((arg >> 16) & 0xff) as usize;
        let value = ((arg >> 8) & 0xff) as u8;
        h.trace(Trace::Switch {
            access,
            index: index as u32,
            value: u32::from(value),
            set: arg & 3,
        });

        if index >= ext_csd::MODES_LEN {
            h.log(
                Log::GuestError,
                format_args!("MMC switching illegal offset\n"),
            );
            self.status.set(csr::SWITCH_ERROR);
            return;
        }
        let old = self.ext_csd[index];
        let new = match access {
            0 => {
                h.log(
                    Log::Unimp,
                    format_args!("MMC Command set switching not supported\n"),
                );
                return;
            }
            1 => old | value,
            2 => old & !value,
            _ => value,
        };
        if index == ext_csd::PART_CONFIG {
            let part = new & ext_csd::PART_CONFIG_ACC_MASK;
            let bad = match part {
                ext_csd::PART_CONFIG_ACC_DEFAULT => false,
                ext_csd::PART_CONFIG_ACC_BOOT1 | ext_csd::PART_CONFIG_ACC_BOOT2 => {
                    self.cfg.boot_part_size == 0
                }
                ext_csd::PART_CONFIG_ACC_RPMB => self.cfg.rpmb_part_size == 0,
                // General purpose partitions are not modelled.
                _ => true,
            };
            if bad {
                h.log(
                    Log::GuestError,
                    format_args!("MMC switching to illegal partition\n"),
                );
                self.status.set(csr::SWITCH_ERROR);
                return;
            }
        }
        h.trace(Trace::ExtCsdUpdate {
            index: index as u32,
            old,
            new,
        });
        self.ext_csd[index] = new;
    }

    fn lock_command<H: Host>(&mut self, h: &mut H) {
        let d = &self.buf;
        let erase = d[0] & 0x08 != 0;
        let lock = d[0] & 0x04 != 0;
        let clr_pwd = d[0] & 0x02 != 0;
        let set_pwd = d[0] & 0x01 != 0;
        let mut pwd_len = if self.blk_len > 1 { u32::from(d[1]) } else { 0 };

        h.trace(if lock { Trace::Lock } else { Trace::Unlock });

        if erase {
            if !self.locked()
                || self.blk_len > 1
                || set_pwd
                || clr_pwd
                || lock
                || self.wp_switch
                || self.csd[14] & 0x20 != 0
            {
                self.status.set(csr::LOCK_UNLOCK_FAILED);
                return;
            }
            self.wp_groups.clear();
            self.csd[14] &= !0x10;
            self.status.set_locked(false);
            self.pwd_len = 0;
            // The image itself is not erased.
            h.log(
                Log::HostError,
                format_args!("SD: Card force-erased by CMD42"),
            );
            return;
        }

        // PWD_LEN equal to the current length carries just the password
        // (lock/unlock); a longer one also carries a new password.
        if self.blk_len < 2 + pwd_len || pwd_len < self.pwd_len || pwd_len > self.pwd_len + 16 {
            self.status.set(csr::LOCK_UNLOCK_FAILED);
            return;
        }
        let cur = self.pwd_len as usize;
        if cur != 0 && self.pwd[..cur] != self.buf[2..2 + cur] {
            self.status.set(csr::LOCK_UNLOCK_FAILED);
            return;
        }

        pwd_len -= self.pwd_len;
        let locked = self.locked();
        if (pwd_len != 0 && !set_pwd)
            || (clr_pwd && (set_pwd || lock))
            || (lock && self.pwd_len == 0 && !set_pwd)
            || (!set_pwd && !clr_pwd && ((locked && lock) || (!locked && !lock)))
        {
            self.status.set(csr::LOCK_UNLOCK_FAILED);
            return;
        }

        if set_pwd {
            let n = pwd_len as usize;
            self.pwd[..n].copy_from_slice(&self.buf[2 + cur..2 + cur + n]);
            self.pwd_len = pwd_len;
        }
        if clr_pwd {
            self.pwd_len = 0;
        }
        self.status.set_locked(lock);
    }

    fn program_cid(&mut self) {
        if self.cid != self.buf[..16] {
            self.status.set(csr::CSD_OVERWRITE);
        }
        if !self.status.any(csr::CSD_OVERWRITE) {
            for i in 0..16 {
                self.cid[i] &= self.buf[i];
            }
        }
    }

    fn program_csd(&mut self) {
        for i in 0..16 {
            let m = regs::CSD_RW_MASK[i];
            if (self.csd[i] | m) != (self.buf[i] | m) {
                self.status.set(csr::CSD_OVERWRITE);
            }
        }
        // Copy flag (OTP) and permanent write protect.
        if self.csd[14] & !self.buf[14] & 0x60 != 0 {
            self.status.set(csr::CSD_OVERWRITE);
        }
        if !self.status.any(csr::CSD_OVERWRITE) {
            for i in 0..16 {
                self.csd[i] |= regs::CSD_RW_MASK[i];
                self.csd[i] &= self.buf[i];
            }
        }
    }

    // ------------------------------------------------------------------
    // RPMB
    // ------------------------------------------------------------------

    /// MAC over `num_blocks` frames, the last one being `frame`; the
    /// earlier ones are rebuilt from the image (a hash state cannot be
    /// migrated, so the MAC is computed in one go at the last block).
    fn rpmb_calc_hmac<H: Host>(
        &self,
        h: &mut H,
        frame: &[u8; 512],
        num_blocks: u32,
    ) -> Option<[u8; 32]> {
        let Some(mut mac) = h.hmac_new(&self.rpmb.key) else {
            return None;
        };
        if num_blocks > 1 {
            let mut chunk = [0u8; rpmb::HASH_LEN];
            let tail = rpmb::DATA_LEN as usize;
            chunk[tail..].copy_from_slice(&frame[rpmb::NONCE.start..]);
            let mut offset =
                u64::from(rpmb::be16(frame, rpmb::ADDRESS)) * rpmb::DATA_LEN + self.part_offset();
            for _ in 1..num_blocks {
                if h.read(offset, &mut chunk[..tail]).is_err() {
                    h.log(
                        Log::HostError,
                        format_args!("sd_blk_read: read error on host side"),
                    );
                    return None;
                }
                if h.hmac_update(&mut mac, &chunk).is_err() {
                    return None;
                }
                offset += rpmb::DATA_LEN;
            }
        }
        h.hmac_final(mac, &frame[rpmb::DATA.start..])
    }

    fn rpmb_read<H: Host>(&mut self, h: &mut H, left: u32) {
        let resp = rpmb::be16(&self.rpmb.result, rpmb::REQ_RESP);
        let result = rpmb::be16(&self.rpmb.result, rpmb::RESULT);
        let mut curr_block: u32 = 0;

        if (result & !rpmb::RESULT_COUNTER_EXPIRED) == rpmb::RESULT_OK
            && resp == rpmb::resp(rpmb::REQ_AUTH_DATA_READ)
        {
            curr_block = u32::from(rpmb::be16(&self.rpmb.result, rpmb::ADDRESS));
            if rpmb::be16(&self.rpmb.result, rpmb::BLOCK_COUNT) == 0 {
                rpmb::set_be16(&mut self.rpmb.result, rpmb::BLOCK_COUNT, left as u16);
            } else {
                curr_block = curr_block
                    .wrapping_add(u32::from(rpmb::be16(&self.rpmb.result, rpmb::BLOCK_COUNT)))
                    .wrapping_sub(left);
            }
            let addr = u64::from(curr_block) * rpmb::DATA_LEN + self.part_offset();
            if h.read(addr, &mut self.rpmb.result[rpmb::DATA]).is_err() {
                h.log(
                    Log::HostError,
                    format_args!("sd_blk_read: read error on host side"),
                );
                self.rpmb.result[rpmb::DATA].fill(0);
                rpmb::set_be16(
                    &mut self.rpmb.result,
                    rpmb::RESULT,
                    rpmb::RESULT_READ_FAILURE | (result & rpmb::RESULT_COUNTER_EXPIRED),
                );
            }
            if left == 1 {
                let n = u32::from(rpmb::be16(&self.rpmb.result, rpmb::BLOCK_COUNT));
                let frame = self.rpmb.result;
                match self.rpmb_calc_hmac(h, &frame, n) {
                    Some(mac) => self.rpmb.result[rpmb::KEY_MAC].copy_from_slice(&mac),
                    None => self.rpmb_auth_failure(),
                }
            }
        } else {
            let frame = self.rpmb.result;
            match self.rpmb_calc_hmac(h, &frame, 1) {
                Some(mac) => self.rpmb.result[rpmb::KEY_MAC].copy_from_slice(&mac),
                None => self.rpmb_auth_failure(),
            }
        }
        self.buf = self.rpmb.result;
        h.trace(Trace::RpmbReadBlock {
            resp,
            addr: curr_block as u16,
            result: rpmb::be16(&self.rpmb.result, rpmb::RESULT),
        });
    }

    fn rpmb_auth_failure(&mut self) {
        self.rpmb.result[rpmb::DATA].fill(0);
        rpmb::set_be16(
            &mut self.rpmb.result,
            rpmb::RESULT,
            rpmb::RESULT_AUTH_FAILURE,
        );
    }

    fn rpmb_write<H: Host>(&mut self, h: &mut H, left: u32) {
        let frame = self.buf;
        let req = rpmb::be16(&frame, rpmb::REQ_RESP);

        if req != rpmb::REQ_READ_RESULT {
            self.rpmb_request(h, &frame, req, left);
        }
        if self.rpmb.write_counter == u32::MAX {
            let r = rpmb::be16(&self.rpmb.result, rpmb::RESULT);
            rpmb::set_be16(
                &mut self.rpmb.result,
                rpmb::RESULT,
                r | rpmb::RESULT_COUNTER_EXPIRED,
            );
        }
        h.trace(Trace::RpmbWriteBlock {
            req,
            result: rpmb::be16(&self.rpmb.result, rpmb::RESULT),
        });
    }

    fn rpmb_request<H: Host>(&mut self, h: &mut H, frame: &[u8; 512], req: u16, left: u32) {
        let res = &mut self.rpmb.result;
        res.fill(0);
        res[rpmb::NONCE].copy_from_slice(&frame[rpmb::NONCE]);
        rpmb::set_be16(res, rpmb::RESULT, rpmb::RESULT_OK);
        rpmb::set_be16(res, rpmb::REQ_RESP, rpmb::resp(req));

        let fail = |card: &mut Card, code: u16| {
            rpmb::set_be16(&mut card.rpmb.result, rpmb::RESULT, code);
        };

        if !self.rpmb.key_set && req != rpmb::REQ_PROGRAM_AUTH_KEY {
            return fail(self, rpmb::RESULT_NO_AUTH_KEY);
        }
        match req {
            rpmb::REQ_PROGRAM_AUTH_KEY => {
                if self.rpmb.key_set {
                    return fail(self, rpmb::RESULT_WRITE_FAILURE);
                }
                self.rpmb.key.copy_from_slice(&frame[rpmb::KEY_MAC]);
                self.rpmb.key_set = true;
            }
            rpmb::REQ_READ_WRITE_COUNTER => {
                let wc = self.rpmb.write_counter;
                rpmb::set_be32(&mut self.rpmb.result, rpmb::WRITE_COUNTER, wc);
            }
            rpmb::REQ_AUTH_DATA_WRITE => {
                // Only single-block writes are supported.
                if left != 1 {
                    return fail(self, rpmb::RESULT_GENERAL_FAILURE);
                }
                if self.rpmb.write_counter == u32::MAX {
                    return fail(self, rpmb::RESULT_WRITE_FAILURE);
                }
                match self.rpmb_calc_hmac(h, frame, 1) {
                    Some(mac) if mac[..] == frame[rpmb::KEY_MAC] => {}
                    _ => return fail(self, rpmb::RESULT_AUTH_FAILURE),
                }
                if rpmb::be32(frame, rpmb::WRITE_COUNTER) != self.rpmb.write_counter {
                    return fail(self, rpmb::RESULT_COUNTER_FAILURE);
                }
                self.rpmb.result[rpmb::ADDRESS].copy_from_slice(&frame[rpmb::ADDRESS]);
                let addr = u64::from(rpmb::be16(frame, rpmb::ADDRESS)) * rpmb::DATA_LEN
                    + self.part_offset();
                if h.write(addr, &frame[rpmb::DATA]).is_err() {
                    h.log(
                        Log::HostError,
                        format_args!("sd_blk_write: write error on host side"),
                    );
                    fail(self, rpmb::RESULT_WRITE_FAILURE);
                } else {
                    self.rpmb.write_counter += 1;
                }
                let wc = self.rpmb.write_counter;
                rpmb::set_be32(&mut self.rpmb.result, rpmb::WRITE_COUNTER, wc);
            }
            rpmb::REQ_AUTH_DATA_READ => {
                self.rpmb.result[rpmb::ADDRESS].copy_from_slice(&frame[rpmb::ADDRESS]);
            }
            _ => {
                h.log(
                    Log::Unimp,
                    format_args!("RPMB request {req} not implemented\n"),
                );
                fail(self, rpmb::RESULT_GENERAL_FAILURE);
            }
        }
    }

    // ------------------------------------------------------------------
    // DAT lines
    // ------------------------------------------------------------------

    /// Clock data out of the card (`SDCardClass::read_data`).  Returns
    /// the number of bytes produced, at least 1 for a non-empty `out`.
    pub fn read_data<H: Host>(&mut self, h: &mut H, out: &mut [u8]) -> usize {
        let len = out.len();
        if !h.inserted() {
            out.fill(0);
            return len;
        }
        let CardState::Sending(tx) = self.state else {
            h.log(
                Log::GuestError,
                format_args!("sd_read_data: not in Sending-Data state\n"),
            );
            out.fill(0);
            return len;
        };
        if self.status.any(csr::ADDRESS_ERROR | csr::WP_VIOLATION) {
            out.fill(0);
            return len;
        }
        let (size, blk_len) = match tx.src {
            TxSrc::Buf { len } => (u64::from(len), self.eff_blk_len()),
            TxSrc::Blocks(run) | TxSrc::Failed(run) => (u64::from(run.blk_len), run.blk_len),
        };
        h.trace(Trace::ReadData {
            proto: self.proto.name,
            name: self.last_cmd_name,
            cmd: tx.cmd,
            off: tx.off,
            size,
            blk_len,
        });

        let (n, next) = self.read_step(h, tx, out);
        self.goto(h, next, tx.cmd);
        n
    }

    /// One step of an outgoing transfer: fill `out` and return how many
    /// bytes were produced, and the state that follows.
    fn read_step<H: Host>(&mut self, h: &mut H, mut tx: Tx, out: &mut [u8]) -> (usize, CardState) {
        let (total, mut run) = match tx.src {
            TxSrc::Buf { len } => (len, None),
            TxSrc::Blocks(run) => (run.blk_len, Some(run)),
            TxSrc::Failed(run) => {
                // The block is checked again on each access, which reports
                // the error again.
                let _ = self.address_in_range(h, "READ_MULTIPLE_BLOCK", run.addr, run.blk_len);
                let n = min(out.len(), BLOCK_RUN_STEP);
                out[..n].fill(0);
                return (n, CardState::Sending(tx));
            }
        };
        if let Some(run) = run.as_ref().filter(|_| tx.off == 0) {
            if !self.address_in_range(h, "READ_MULTIPLE_BLOCK", run.addr, run.blk_len) {
                let n = min(out.len(), BLOCK_RUN_STEP);
                out[..n].fill(0);
                tx.src = TxSrc::Failed(*run);
                return (n, CardState::Sending(tx));
            }
            if self.rpmb_selected() {
                self.rpmb_read(h, run.left_count());
            } else {
                self.blk_read(h, run.addr, run.blk_len);
            }
        }

        let off = tx.off as usize;
        let step = if run.is_some() {
            BLOCK_RUN_STEP
        } else {
            usize::MAX
        };
        let n = min(total as usize - off, min(out.len(), step));
        out[..n].copy_from_slice(&self.buf[off..off + n]);
        tx.off += n as u32;
        if tx.off < total {
            return (n, CardState::Sending(tx));
        }
        match run.as_mut() {
            None => (n, CardState::TRANSFER),
            Some(run) => {
                if run.advance() {
                    return (n, CardState::TRANSFER);
                }
                tx.off = 0;
                tx.src = TxSrc::Blocks(*run);
                (n, CardState::Sending(tx))
            }
        }
    }

    /// Clock data into the card (`SDCardClass::write_data`).  Returns the
    /// number of bytes consumed, at least 1 for a non-empty `data`.
    pub fn write_data<H: Host>(&mut self, h: &mut H, data: &[u8]) -> usize {
        let len = data.len();
        if !h.inserted() {
            return len;
        }
        let CardState::Receiving(rx) = self.state else {
            h.log(
                Log::GuestError,
                format_args!("sd_write_data: not in Receiving-Data state\n"),
            );
            return len;
        };
        if self.status.any(csr::ADDRESS_ERROR | csr::WP_VIOLATION) {
            return len;
        }
        if h.trace_write_data_enabled() {
            h.trace(Trace::WriteData {
                proto: self.proto.name,
                name: self.last_cmd_name,
                cmd: rx.cmd,
                off: rx.off,
                data,
            });
        }

        let (n, next) = self.write_step(h, rx, data);
        self.goto(h, next, rx.cmd);
        n
    }

    /// One step of an incoming transfer: consume from `data` and return
    /// how many bytes were taken, and the state that follows.
    fn write_step<H: Host>(&mut self, h: &mut H, mut rx: Rx, data: &[u8]) -> (usize, CardState) {
        match rx.dst {
            RxDst::Discard(run) => {
                // The block is checked again on each access, which reports
                // the error again.
                let _ = self.block_writable(h, &run);
                (min(data.len(), BLOCK_RUN_STEP), CardState::Receiving(rx))
            }
            RxDst::Blocks(mut run) => {
                if rx.off == 0 && !self.block_writable(h, &run) {
                    rx.dst = RxDst::Discard(run);
                    return (min(data.len(), BLOCK_RUN_STEP), CardState::Receiving(rx));
                }
                let step = min(data.len(), BLOCK_RUN_STEP);
                let n = self.fill_buf(&mut rx, run.blk_len, &data[..step]);
                if rx.off < run.blk_len {
                    return (n, CardState::Receiving(rx));
                }
                if self.rpmb_selected() {
                    self.rpmb_write(h, run.left_count());
                } else {
                    self.blk_write(h, run.addr, run.blk_len);
                }
                self.blk_written += 1;
                self.csd[14] |= 0x40;
                if run.advance() {
                    return (n, CardState::TRANSFER);
                }
                rx.off = 0;
                rx.dst = RxDst::Blocks(run);
                (n, CardState::Receiving(rx))
            }
            dst => {
                // Single-buffer destinations: fill, then act once complete.
                let n = self.fill_buf(&mut rx, dst.len(), data);
                if rx.off < dst.len() {
                    return (n, CardState::Receiving(rx));
                }
                match dst {
                    RxDst::Block {
                        addr,
                        blk_len,
                        write_protected,
                    } => {
                        if write_protected {
                            self.status.set(csr::WP_VIOLATION);
                        } else {
                            self.blk_write(h, addr, blk_len);
                            self.blk_written += 1;
                            self.csd[14] |= 0x40;
                        }
                    }
                    RxDst::Cid => self.program_cid(),
                    RxDst::Csd => self.program_csd(),
                    RxDst::Lock { .. } => self.lock_command(h),
                    RxDst::GenCmd { .. } => {}
                    RxDst::Blocks(_) | RxDst::Discard(_) => unreachable!(),
                }
                (n, CardState::TRANSFER)
            }
        }
    }

    /// Whether the current block of a multiple block write may be
    /// written; reports why not in the status.
    fn block_writable<H: Host>(&mut self, h: &mut H, run: &BlockRun) -> bool {
        if !self.address_in_range(h, "WRITE_MULTIPLE_BLOCK", run.addr, run.blk_len) {
            return false;
        }
        if self.wp_block(run.addr) {
            self.status.set(csr::WP_VIOLATION);
            return false;
        }
        true
    }

    /// Copy from `data` into the buffer at the transfer offset, up to
    /// `total` bytes; returns how many were taken.
    #[inline]
    fn fill_buf(&mut self, rx: &mut Rx, total: u32, data: &[u8]) -> usize {
        let off = rx.off as usize;
        let n = min(total as usize - off, data.len());
        self.buf[off..off + n].copy_from_slice(&data[..n]);
        rx.off += n as u32;
        n
    }
}
