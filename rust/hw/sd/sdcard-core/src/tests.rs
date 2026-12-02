// SPDX-License-Identifier: GPL-2.0-or-later
// Local experiment, not for upstream submission.

use core::fmt;

use crate::{
    card::{Card, Config, Rsp},
    host::{Host, Log, Trace},
    migrate::Legacy,
    proto::Kind,
    regs::{csr, ocr},
    state::{CardState, StateId},
};

struct TestHost {
    /// Backing data for the start of the image; the rest reads as zero.
    image: Vec<u8>,
    size: u64,
    now: u64,
    timer: Option<u64>,
    transitions: Vec<(StateId, StateId)>,
    logs: Vec<String>,
    rng: u32,
    errors: usize,
}

impl TestHost {
    fn new(size: usize) -> Self {
        let backed = size.min(8 << 20);
        let image = (0..backed).map(|i| (i * 7 + i / 512) as u8).collect();
        TestHost {
            image,
            size: size as u64,
            now: 0,
            timer: None,
            transitions: Vec::new(),
            logs: Vec::new(),
            rng: 0x1234_5678,
            errors: 0,
        }
    }
}

fn state_by_name(name: &core::ffi::CStr) -> StateId {
    StateId::ALL.into_iter().find(|s| s.name() == name).unwrap()
}

impl Host for TestHost {
    type Hmac = u64;

    fn inserted(&self) -> bool {
        true
    }
    fn sectors(&self) -> u64 {
        self.size / 512
    }
    fn read_only(&self) -> bool {
        false
    }
    fn read(&mut self, offset: u64, buf: &mut [u8]) -> Result<(), ()> {
        if offset + buf.len() as u64 > self.size {
            return Err(());
        }
        let o = offset as usize;
        match self.image.get(o..o + buf.len()) {
            Some(src) => buf.copy_from_slice(src),
            None => buf.fill(0),
        }
        Ok(())
    }
    fn write(&mut self, offset: u64, buf: &[u8]) -> Result<(), ()> {
        if offset + buf.len() as u64 > self.size {
            return Err(());
        }
        let o = offset as usize;
        if let Some(dst) = self.image.get_mut(o..o + buf.len()) {
            dst.copy_from_slice(buf);
        }
        Ok(())
    }
    // A toy MAC: good enough to test the RPMB protocol flow.
    fn hmac_new(&mut self, key: &[u8; 32]) -> Option<u64> {
        Some(key.iter().fold(0xcbf2_9ce4_8422_2325, |h, &b| {
            (h ^ u64::from(b)).wrapping_mul(0x100_0000_01b3)
        }))
    }
    fn hmac_update(&mut self, h: &mut u64, data: &[u8]) -> Result<(), ()> {
        for &b in data {
            *h = (*h ^ u64::from(b)).wrapping_mul(0x100_0000_01b3);
        }
        Ok(())
    }
    fn hmac_final(&mut self, mut h: u64, data: &[u8]) -> Option<[u8; 32]> {
        self.hmac_update(&mut h, data).ok()?;
        let mut out = [0u8; 32];
        for c in out.chunks_mut(8) {
            c.copy_from_slice(&h.to_le_bytes());
        }
        Some(out)
    }
    fn random_u16(&mut self) -> u16 {
        self.rng = self.rng.wrapping_mul(1_103_515_245).wrapping_add(12345);
        (self.rng >> 16) as u16
    }
    fn now_ns(&self) -> u64 {
        self.now
    }
    fn power_timer_arm(&mut self, deadline_ns: u64) {
        self.timer = Some(deadline_ns);
    }
    fn power_timer_cancel(&mut self) {
        self.timer = None;
    }
    fn power_timer_pending(&self) -> bool {
        self.timer.is_some()
    }
    fn trace(&mut self, ev: Trace<'_>) {
        if let Trace::Transition { from, to, .. } = ev {
            self.transitions
                .push((state_by_name(from), state_by_name(to)));
        }
    }
    fn log(&mut self, kind: Log, args: fmt::Arguments<'_>) {
        if kind == Log::HostError {
            self.errors += 1;
        }
        self.logs.push(args.to_string());
    }
}

struct Rig {
    card: Card,
    h: TestHost,
}

impl Rig {
    fn new(kind: Kind, size: usize) -> Rig {
        Rig::with_cfg(
            Config {
                kind,
                spec_version: 3,
                boot_part_size: 0,
                rpmb_part_size: 0,
                boot_config: 0,
            },
            size,
        )
    }

    fn with_cfg(cfg: Config, size: usize) -> Rig {
        let mut h = TestHost::new(size);
        let mut card = Card::new(cfg);
        card.reset(&mut h);
        Rig { card, h }
    }

    fn cmd(&mut self, cmd: u8, arg: u32) -> Vec<u8> {
        let mut resp = [0u8; 16];
        let n = self.card.do_command(&mut self.h, cmd, arg, &mut resp);
        resp[..n].to_vec()
    }

    fn acmd(&mut self, cmd: u8, arg: u32) -> Vec<u8> {
        let rca = u32::from(self.card.rca) << 16;
        self.cmd(55, rca);
        self.cmd(cmd, arg)
    }

    fn id(&self) -> StateId {
        self.card.state().id()
    }

    fn read(&mut self, n: usize, chunk: usize) -> Vec<u8> {
        let mut out = vec![0u8; n];
        let mut pos = 0;
        while pos < n {
            let end = (pos + chunk).min(n);
            let got = self.card.read_data(&mut self.h, &mut out[pos..end]);
            assert!(got >= 1);
            pos += got;
        }
        out
    }

    fn write(&mut self, data: &[u8], chunk: usize) {
        let mut pos = 0;
        while pos < data.len() {
            let end = (pos + chunk).min(data.len());
            let got = self.card.write_data(&mut self.h, &data[pos..end]);
            assert!(got >= 1);
            pos += got;
        }
    }

    /// Standard SD initialisation, up to transfer state.
    fn init_sd(&mut self) {
        self.cmd(0, 0);
        assert_eq!(self.cmd(8, 0x1aa), vec![0, 0, 0x01, 0xaa]);
        // Enquiry ACMD41 arms the power-up timer.
        self.acmd(41, 0);
        assert!(!self.card.powered_up());
        assert!(self.h.timer.is_some());
        self.acmd(41, 0x4030_0000);
        assert!(self.card.powered_up());
        assert_eq!(self.id(), StateId::Ready);
        assert_eq!(self.cmd(2, 0).len(), 16);
        assert_eq!(self.id(), StateId::Identification);
        let r6 = self.cmd(3, 0);
        assert_eq!(u16::from_be_bytes([r6[0], r6[1]]), self.card.rca);
        assert_eq!(self.id(), StateId::Standby);
        let rca = u32::from(self.card.rca) << 16;
        assert_eq!(self.cmd(9, rca).len(), 16);
        self.cmd(7, rca);
        assert_eq!(self.id(), StateId::Transfer);
    }
}

const MIB: usize = 1 << 20;

#[test]
fn sd_single_and_multi_block_io() {
    let mut r = Rig::new(Kind::Sd, 4 * MIB);
    r.init_sd();
    assert!(!r.card.high_capacity());

    // CMD17
    r.cmd(17, 1024);
    assert_eq!(r.id(), StateId::SendingData);
    let got = r.read(512, 7);
    assert_eq!(got, r.h.image[1024..1536]);
    assert_eq!(r.id(), StateId::Transfer);

    // CMD23 + CMD18: stops by itself after 3 blocks.
    r.cmd(23, 3);
    r.cmd(18, 2048);
    let got = r.read(3 * 512, 100);
    assert_eq!(got, r.h.image[2048..2048 + 3 * 512]);
    assert_eq!(r.id(), StateId::Transfer);

    // CMD24
    let data: Vec<u8> = (0..512).map(|i| (i ^ 0x5a) as u8).collect();
    r.cmd(24, 512 * 10);
    r.write(&data, 64);
    assert_eq!(r.id(), StateId::Transfer);
    assert_eq!(&r.h.image[5120..5632], &data[..]);

    // Open-ended CMD25 terminated by CMD12, with a partial block dropped.
    let data: Vec<u8> = (0..1300).map(|i| (i % 251) as u8).collect();
    r.cmd(25, 512 * 20);
    r.write(&data, 333);
    assert_eq!(r.id(), StateId::ReceivingData);
    r.cmd(12, 0);
    assert_eq!(r.id(), StateId::Transfer);
    assert_eq!(&r.h.image[512 * 20..512 * 22], &data[..1024]);
    assert_eq!(r.card.blk_written, 2);
}

#[test]
fn status_query_does_not_hijack_a_transfer() {
    let mut r = Rig::new(Kind::Sd, 4 * MIB);
    r.init_sd();
    r.cmd(18, 0);
    let a = r.read(256, 256);
    let rca = u32::from(r.card.rca) << 16;
    let st = r.cmd(13, rca);
    let st = u32::from_be_bytes([st[0], st[1], st[2], st[3]]);
    assert_eq!((st & csr::CURRENT_STATE) >> csr::CURRENT_STATE_SHIFT, 5);
    let b = r.read(768, 256);
    assert_eq!(a, r.h.image[..256]);
    assert_eq!(b, r.h.image[256..1024]);
    r.cmd(12, 0);
    assert_eq!(r.id(), StateId::Transfer);
}

#[test]
fn illegal_command_is_reported_in_the_next_response() {
    let mut r = Rig::new(Kind::Sd, 4 * MIB);
    r.init_sd();
    // CMD2 is illegal in transfer state.
    assert_eq!(r.cmd(2, 0), Vec::<u8>::new());
    assert!(r.card.status.any(csr::ILLEGAL_COMMAND));
    let rca = u32::from(r.card.rca) << 16;
    let st = r.cmd(13, rca);
    let st = u32::from_be_bytes([st[0], st[1], st[2], st[3]]);
    assert_ne!(st & csr::ILLEGAL_COMMAND, 0);
    assert!(!r.card.status.any(csr::ILLEGAL_COMMAND));
}

#[test]
fn write_protected_group_discards_data() {
    let mut r = Rig::new(Kind::Sd, 4 * MIB);
    r.init_sd();
    r.cmd(28, 0); // protect group 0
    let before = r.h.image[..512].to_vec();
    r.cmd(24, 0);
    r.write(&[0u8; 512], 512);
    assert_eq!(r.h.image[..512], before[..]);
}

#[test]
fn high_capacity_card() {
    let mut r = Rig::new(Kind::Sd, 4096 * MIB + 0);
    r.cmd(0, 0);
    r.acmd(41, 0x4030_0000);
    assert!(r.card.high_capacity());
    r.cmd(2, 0);
    r.cmd(3, 0);
    let rca = u32::from(r.card.rca) << 16;
    r.cmd(7, rca);
    r.cmd(17, 3); // block address
    assert_eq!(r.read(512, 512), r.h.image[1536..2048]);
    // Class 6 commands are illegal on high capacity cards.
    assert_eq!(r.cmd(28, 0), Vec::<u8>::new());
    assert!(r.card.status.any(csr::ILLEGAL_COMMAND));
}

#[test]
fn spi_flow() {
    let mut r = Rig::new(Kind::Spi, 4 * MIB);
    assert!(r.card.powered_up());
    assert_eq!(r.cmd(0, 0), vec![1]); // R1: idle
    assert_eq!(r.cmd(8, 0x1aa).len(), 5);
    r.cmd(55, 0);
    assert_eq!(r.cmd(41, 0), vec![0]);
    assert_eq!(r.id(), StateId::Ready);
    r.cmd(9, 0); // CSD on the DAT lines
    assert_eq!(r.read(16, 16), r.card.csd);
    assert_eq!(r.id(), StateId::Transfer);
    r.cmd(17, 512);
    assert_eq!(r.read(512, 1), r.h.image[512..1024]);
    // Unknown command: R1 with the illegal bit.
    assert_eq!(r.cmd(60, 0), vec![1 << 2]);
}

#[test]
fn locked_card_rejects_data_commands() {
    let mut r = Rig::new(Kind::Sd, 4 * MIB);
    r.init_sd();
    // Set a 4-byte password and lock: blk_len = 2 + 4.
    r.cmd(16, 6);
    r.cmd(42, 0);
    r.write(&[0x05, 4, b'p', b'a', b's', b's'], 6);
    assert!(r.card.locked());
    assert_eq!(r.card.pwd_len, 4);
    assert_eq!(r.cmd(17, 0), Vec::<u8>::new());
    assert_eq!(r.id(), StateId::Transfer);
    // Unlock.
    r.cmd(42, 0);
    r.write(&[0x00, 4, b'p', b'a', b's', b's'], 6);
    assert!(!r.card.locked());
}

#[test]
fn emmc_sleep_awake() {
    let cfg = Config {
        kind: Kind::Emmc,
        spec_version: 3,
        boot_part_size: 128 * 1024,
        rpmb_part_size: 128 * 1024,
        boot_config: 0,
    };
    let mut r = Rig::with_cfg(cfg, 8 * MIB + 3 * 128 * 1024);
    r.cmd(0, 0);
    r.cmd(1, 0x40ff_8080);
    r.cmd(2, 0);
    r.cmd(3, 2 << 16);
    assert_eq!(r.card.rca, 2);
    r.cmd(5, 1 << 15);
    assert_eq!(r.id(), StateId::Sleep);
    // Anything but CMD0/CMD5 is ignored while asleep.
    assert_eq!(r.cmd(13, 2 << 16), Vec::<u8>::new());
    r.cmd(5, 0);
    assert_eq!(r.id(), StateId::Standby);
    // Selecting boot partition 1 and reading from it.
    r.cmd(7, 2 << 16);
    r.cmd(6, (3 << 24) | (179 << 16) | (1 << 8));
    assert_eq!(r.card.part_offset(), 0);
    r.cmd(17, 0);
    assert_eq!(r.read(512, 512), r.h.image[..512]);
    // General purpose partitions are rejected instead of aborting.
    r.cmd(6, (3 << 24) | (179 << 16) | (5 << 8));
    assert!(r.card.status.any(csr::SWITCH_ERROR));
}

#[test]
fn emmc_rpmb_program_key_and_counter() {
    use crate::regs::rpmb;
    let cfg = Config {
        kind: Kind::Emmc,
        spec_version: 3,
        boot_part_size: 0,
        rpmb_part_size: 128 * 1024,
        boot_config: 0,
    };
    let mut r = Rig::with_cfg(cfg, 8 * MIB + 128 * 1024);
    r.cmd(0, 0);
    r.cmd(1, 0x40ff_8080);
    r.cmd(2, 0);
    r.cmd(3, 1 << 16);
    r.cmd(7, 1 << 16);
    r.cmd(6, (3 << 24) | (179 << 16) | (3 << 8)); // RPMB partition

    let mut frame = [0u8; 512];
    frame[rpmb::KEY_MAC].fill(0x42);
    frame[rpmb::REQ_RESP].copy_from_slice(&rpmb::REQ_PROGRAM_AUTH_KEY.to_be_bytes());
    r.cmd(23, 1);
    r.cmd(25, 0);
    r.write(&frame, 512);
    assert_eq!(r.id(), StateId::Transfer);
    assert!(r.card.rpmb.key_set);

    // Read the result register back.
    r.cmd(23, 1);
    r.cmd(18, 0);
    let res: [u8; 512] = r.read(512, 512).try_into().unwrap();
    assert_eq!(rpmb::be16(&res, rpmb::RESULT), rpmb::RESULT_OK);
    assert_eq!(
        rpmb::be16(&res, rpmb::REQ_RESP),
        rpmb::resp(rpmb::REQ_PROGRAM_AUTH_KEY)
    );
}

#[test]
fn power_up_timer() {
    let mut r = Rig::new(Kind::Sd, 4 * MIB);
    r.acmd(41, 0);
    assert!(r.h.timer.is_some());
    r.card.power_timer_expired(&mut r.h);
    assert_ne!(r.card.ocr & ocr::CARD_POWER_UP, 0);
    // A reset cancels a pending power-up.
    r.card.reset(&mut r.h);
    r.acmd(41, 0);
    r.cmd(0, 0);
    assert!(r.h.timer.is_none());
}

#[test]
fn transitions_are_traced() {
    let mut r = Rig::new(Kind::Sd, 4 * MIB);
    r.h.transitions.clear();
    r.init_sd();
    use StateId::*;
    let t = &r.h.transitions;
    assert!(t.contains(&(Idle, Ready)));
    assert!(t.contains(&(Ready, Identification)));
    assert!(t.contains(&(Identification, Standby)));
    assert_eq!(t.last(), Some(&(Standby, Transfer)));
}

/// Tiny deterministic PRNG for the fuzz tests.
struct Lcg(u64);
impl Lcg {
    fn next(&mut self) -> u32 {
        self.0 = self
            .0
            .wrapping_mul(6_364_136_223_846_793_005)
            .wrapping_add(1);
        (self.0 >> 33) as u32
    }
}

fn fuzz_step(r: &mut Rig, rng: &mut Lcg) {
    match rng.next() % 4 {
        0 | 1 => {
            let cmd = (rng.next() % 64) as u8;
            let arg = match rng.next() % 4 {
                0 => 0,
                1 => u32::from(r.card.rca) << 16,
                2 => rng.next() % 64 * 512,
                _ => rng.next(),
            };
            r.cmd(cmd, arg);
        }
        2 => {
            let n = 1 + (rng.next() % 600) as usize;
            let mut buf = vec![0u8; n];
            let got = r.card.read_data(&mut r.h, &mut buf);
            assert!(got >= 1 && got <= n);
        }
        _ => {
            let n = 1 + (rng.next() % 600) as usize;
            let buf = vec![rng.next() as u8; n];
            let got = r.card.write_data(&mut r.h, &buf);
            assert!(got >= 1 && got <= n);
        }
    }
    r.card.check_invariants().unwrap();
}

#[test]
fn fuzz_invariants() {
    for kind in [Kind::Sd, Kind::Spi, Kind::Emmc] {
        let mut rng = Lcg(kind as u64 + 1);
        let cfg = Config {
            kind,
            spec_version: 3,
            boot_part_size: if kind == Kind::Emmc { 128 * 1024 } else { 0 },
            rpmb_part_size: if kind == Kind::Emmc { 128 * 1024 } else { 0 },
            boot_config: 0,
        };
        let mut r = Rig::with_cfg(cfg, 4 * MIB + 2 * 3 * 128 * 1024);
        for _ in 0..200_000 {
            fuzz_step(&mut r, &mut rng);
            if rng.next() % 5000 == 0 {
                r.card.reset(&mut r.h);
            }
        }
    }
}

#[test]
fn fuzz_migration_round_trip() {
    for kind in [Kind::Sd, Kind::Spi, Kind::Emmc] {
        let mut rng = Lcg(kind as u64 + 100);
        let cfg = Config {
            kind,
            spec_version: 3,
            boot_part_size: 0,
            rpmb_part_size: if kind == Kind::Emmc { 128 * 1024 } else { 0 },
            boot_config: 0,
        };
        let mut r = Rig::with_cfg(cfg, 4 * MIB + 128 * 1024);
        let mut dst_host = TestHost::new(4 * MIB + 128 * 1024);
        for _ in 0..20_000 {
            fuzz_step(&mut r, &mut rng);

            let mut out = Legacy::default();
            out.save(&r.card);
            let needed = (
                Legacy::data_size_needed(&r.card),
                Legacy::data_cmd_needed(&r.card),
            );

            // Destination: a freshly reset card of the same configuration.
            let mut dst = Card::new(cfg);
            dst.reset(&mut dst_host);
            let mut inp = Legacy::default();
            inp.pre_load(&dst);
            copy_stream(&out, &mut inp, needed);
            inp.load(&mut dst).unwrap();

            assert_eq!(
                normalized(*dst.state()),
                normalized(*r.card.state()),
                "{:?}",
                r.card.state()
            );
            assert_eq!(dst.status, r.card.status);
            assert_eq!(dst.ocr, r.card.ocr);
            assert_eq!(dst.buf, r.card.buf);
            assert_eq!(dst.wp_groups, r.card.wp_groups);
        }
    }
}

/// Failed block transfers resume as plain ones and fail again at the
/// start of their block.
fn normalized(st: CardState) -> CardState {
    use crate::state::{RxDst, TxSrc};
    match st {
        CardState::Sending(mut tx) => {
            if let TxSrc::Failed(run) = tx.src {
                tx.src = TxSrc::Blocks(run);
            }
            CardState::Sending(tx)
        }
        CardState::Receiving(mut rx) => {
            if let RxDst::Discard(run) = rx.dst {
                rx.dst = RxDst::Blocks(run);
            }
            CardState::Receiving(rx)
        }
        st => st,
    }
}

/// What the migration stream carries from `src` into `dst`: every field
/// except the bitmap pointer and size, plus the data-size and data-cmd
/// subsections if sent.
fn copy_stream(src: &Legacy, dst: &mut Legacy, (with_size, with_cmd): (bool, bool)) {
    // SAFETY: both bitmaps have wp_group_bits bits.
    let words = (src.wp_group_bits as usize).div_ceil(64);
    unsafe {
        core::ptr::copy_nonoverlapping(src.wp_group_bmap, dst.wp_group_bmap, words);
    }
    let (ptr, bits) = (dst.wp_group_bmap, dst.wp_group_bits);
    let (dc, ds) = (dst.data_cmd, dst.data_size);
    macro_rules! copy {
        ($($f:ident),*) => { $(dst.$f = src.$f;)* };
    }
    copy!(
        state,
        cid,
        csd,
        rca,
        card_status,
        sd_status,
        vhs,
        blk_len,
        multi_blk_cnt,
        erase_start,
        erase_end,
        pwd,
        pwd_len,
        function_group,
        current_cmd,
        expecting_acmd,
        blk_written,
        data_start,
        data_offset,
        data,
        ocr,
        ext_csd_rw,
        rpmb_result_key_mac,
        rpmb_result_data,
        rpmb_result_nonce,
        rpmb_result_write_counter,
        rpmb_result_address,
        rpmb_result_block_count,
        rpmb_result_result,
        rpmb_result_req_resp,
        rpmb_write_counter,
        rpmb_key,
        rpmb_key_set,
        data_cmd,
        data_size
    );
    dst.wp_group_bmap = ptr;
    dst.wp_group_bits = bits;
    if !with_size {
        dst.data_size = ds;
    }
    if !with_cmd {
        dst.data_cmd = dc;
    }
}

#[test]
fn response_lengths() {
    let mut r = Rig::new(Kind::Sd, 4 * MIB);
    r.init_sd();
    let mut resp = [0u8; 16];
    for (cmd, want) in [(13u8, 4usize), (16, 4), (60, 0)] {
        let rca = u32::from(r.card.rca) << 16;
        let arg = if cmd == 16 { 512 } else { rca };
        assert_eq!(r.card.do_command(&mut r.h, cmd, arg, &mut resp), want);
    }
    let _ = Rsp::R1;
    assert!(matches!(r.card.state(), CardState::Transfer { .. }));
}

#[test]
fn goto_is_the_only_state_writer() {
    let src = include_str!("card.rs");
    assert_eq!(src.matches("self.state = ").count(), 1);
}

#[test]
fn block_run_advance() {
    use crate::state::{BlockRun, ByteAddr};
    use core::num::NonZeroU32;

    let mut run = BlockRun {
        addr: ByteAddr::new(0),
        blk_len: 512,
        left: NonZeroU32::new(2),
    };
    assert!(!run.advance());
    assert_eq!(run.addr.get(), 512);
    assert!(run.advance());
    assert_eq!(run.left_count(), 0);

    let mut open = BlockRun { left: None, ..run };
    assert!(!open.advance());
}

#[test]
fn multi_block_commands_take_the_transfer_payload() {
    use crate::proto::{EMMC, SD, SPI};
    use crate::state::StateSet;

    // CMD18/CMD25 destructure CardState::Transfer: their guard must only
    // admit that state.
    for p in [&SD, &SPI, &EMMC] {
        for cmd in [18, 25] {
            assert_eq!(p.cmd[cmd].allowed, StateSet::of(&[StateId::Transfer]));
        }
    }
}

/// A representative state for each id.
fn sample_state(id: StateId) -> CardState {
    use crate::state::{ByteAddr, Rx, RxDst, Tx, TxSrc};

    match id {
        StateId::SendingData => CardState::Sending(Tx {
            cmd: 17,
            off: 0,
            src: TxSrc::Buf { len: 512 },
        }),
        StateId::ReceivingData => CardState::Receiving(Rx {
            cmd: 24,
            off: 0,
            dst: RxDst::Block {
                addr: ByteAddr::new(0),
                blk_len: 512,
                write_protected: false,
            },
        }),
        id => CardState::simple(id).unwrap(),
    }
}

/// Every command, in every state its table guard admits, reaches its
/// handler without the handler rejecting the state again.  CMD7 is the
/// exception: selecting the card it is already addressed as is refused.
#[test]
fn guards_and_handlers_agree() {
    use crate::proto::Op;

    for kind in [Kind::Sd, Kind::Spi, Kind::Emmc] {
        let proto = kind.proto();
        for app in [false, true] {
            let table = if app { &proto.acmd } else { &proto.cmd };
            for (cmd, spec) in table.iter().enumerate() {
                if !spec.exists() || matches!(spec.op, Op::Optional | Op::Unimplemented) {
                    continue;
                }
                for id in StateId::ALL {
                    if !spec.allowed.contains(id) || id == StateId::Inactive {
                        continue;
                    }
                    if id == StateId::Sleep && !(kind == Kind::Emmc && (cmd == 0 || cmd == 5)) {
                        continue;
                    }
                    for same_rca in [true, false] {
                        let mut r = Rig::new(kind, 4 * MIB);
                        r.card.rca = 0x1234;
                        r.card.state = sample_state(id);
                        r.card.app_cmd = app;
                        r.h.logs.clear();
                        let rca = if same_rca { 0x1234 } else { 0x4321 };
                        r.cmd(cmd as u8, rca << 16 | 512);
                        let wrong_state = r.h.logs.iter().any(|l| l.contains("wrong state"));
                        let expected = spec.op == Op::DeSelectCard
                            && same_rca
                            && matches!(
                                id,
                                StateId::Transfer | StateId::SendingData | StateId::Programming
                            );
                        assert_eq!(
                            wrong_state,
                            expected,
                            "{kind:?} {}CMD{cmd} in {id:?} (same RCA: {same_rca}): {:?}",
                            if app { "A" } else { "" },
                            r.h.logs
                        );
                    }
                }
            }
        }
    }
}
