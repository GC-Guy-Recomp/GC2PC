// gc2pc: DSP HLE for the Nintendo "Zelda"/JAudio DAC microcode (Super Mario Sunshine, Luigi's Mansion, Pikmin, Mario Kart
// Double Dash, Zelda...), ported from the Dolphin Emulator Project (Source/Core/Core/HW/DSPHLE: Zelda.cpp, Zelda.h,
// UCodes.cpp, ROM.cpp, MailHandler.cpp; Copyright 2008 Dolphin Emulator Project, SPDX-License-Identifier: GPL-2.0-or-later).
// Dolphin's classes are kept nearly verbatim; the small shim below stands in for the emulator core they talk to (guest
// RAM, ARAM, the DSP mailbox and interrupt).  The microcode itself is not executed: this is a high-level
// reimplementation of what it does, like the rest of this runtime.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <utility>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

extern "C" {
extern u8* g_mem;     // guest RAM (big-endian bytes), runtime/rt.c
extern u8* g_aram;    // ARAM (big-endian bytes), runtime/hle/audio.c
void dsp_hle_request_irq(void);   // runtime/hle/audio.c: raise the DSP interrupt (delivered when the game allows it)
}
#define ZGUEST_MASK 0x2fffffffu
#define ZARAM_SIZE 0x01000000u

#define INFO_LOG_FMT(...) do {} while (0)
#define DEBUG_LOG_FMT(...) do {} while (0)
#define NOTICE_LOG_FMT(...) do {} while (0)
#define WARN_LOG_FMT(...) do {} while (0)
#define ERROR_LOG_FMT(...) do {} while (0)
#define PanicAlertFmt(fmt, ...) do { static int _n; if (_n++ < 4) fprintf(stderr, "[dsp] zelda hle: %s\n", fmt); } while (0)

namespace Common {
template <typename T> inline T FromBigEndian(T v) {
  if constexpr (sizeof(T) == 1) return v;
  else if constexpr (sizeof(T) == 2) { u16 x; memcpy(&x, &v, 2); x = (u16)((x >> 8) | (x << 8)); T r; memcpy(&r, &x, 2); return r; }
  else { u32 x; memcpy(&x, &v, 4); x = __builtin_bswap32(x); T r; memcpy(&r, &x, 4); return r; }
}
inline u32 HashEctor(const u8* ptr, size_t length) {
  u32 crc = 0;
  for (size_t i = 0; i < length; i++) { crc ^= ptr[i]; crc = (crc << 3) | (crc >> 29); }
  return crc;
}
}  // namespace Common

template <size_t position, size_t bits, typename T>
struct BitField {
  T storage;
  static constexpr T mask() { return (T)(((1ull << bits) - 1) << position); }
  operator T() const { return (T)((storage & mask()) >> position); }
  BitField& operator=(T v) { storage = (T)((storage & ~mask()) | ((T)(v << position) & mask())); return *this; }
};

class PointerWrap { public: template <typename T> void Do(T&) {} };

namespace Memory {
class MemoryManager {
public:
  u8* GetPointerForRange(u32 address, size_t size) const {
    u32 a = address & ZGUEST_MASK;
    if ((u64)a + size > (u64)ZGUEST_MASK + 1) return nullptr;
    return g_mem + a;
  }
  template <typename T> void CopyFromEmuSwapped(T* data, u32 address, size_t size) const {
    const u8* src = GetPointerForRange(address, size); if (!src) return;
    for (size_t i = 0; i < size / sizeof(T); i++) { T v; memcpy(&v, src + i * sizeof(T), sizeof(T)); data[i] = Common::FromBigEndian(v); }
  }
  template <typename T> void CopyToEmuSwapped(u32 address, const T* data, size_t size) const {
    u8* dst = GetPointerForRange(address, size); if (!dst) return;
    for (size_t i = 0; i < size / sizeof(T); i++) { T v = Common::FromBigEndian(data[i]); memcpy(dst + i * sizeof(T), &v, sizeof(T)); }
  }
};
}  // namespace Memory

namespace DSP {
enum { INT_DSP = 0 };
class DSPManager {
public:
  u32 GetARAMSize() const { return g_aram ? ZARAM_SIZE : 0; }
  u8* GetARAMPtr() const { return g_aram; }
  void GenerateDSPInterruptFromDSPEmu(int, int = 0) { dsp_hle_request_irq(); }
};
}  // namespace DSP

namespace Core {
class System {
public:
  Memory::MemoryManager& GetMemory() { return m_mem; }
  const Memory::MemoryManager& GetMemory() const { return m_mem; }
  DSP::DSPManager& GetDSP() { return m_dsp; }
  const DSP::DSPManager& GetDSP() const { return m_dsp; }
  bool IsWii() const { return false; }
private:
  Memory::MemoryManager m_mem; DSP::DSPManager m_dsp;
};
}  // namespace Core

namespace DSP::HLE {
using DSP::INT_DSP;
// MailHandler.cpp
class CMailHandler {
public:
  explicit CMailHandler(DSP::DSPManager& dsp) : m_dsp(dsp) {}
  void PushMail(u32 mail, bool interrupt = false, int = 0) {
    if (interrupt) { if (m_pending_mails.empty()) m_dsp.GenerateDSPInterruptFromDSPEmu(DSP::INT_DSP); else m_pending_mails.front().second = true; }
    m_pending_mails.emplace_back(mail, false);
  }
  bool HasPending() const { return !m_pending_mails.empty(); }
  u32 Read() {   // a full 32-bit read (high then low): the CPU takes the mail
    if (m_pending_mails.empty()) return m_last_mail & 0x7fffffffu;
    m_last_mail = m_pending_mails.front().first; const bool irq = m_pending_mails.front().second; m_pending_mails.pop_front();
    if (irq) m_dsp.GenerateDSPInterruptFromDSPEmu(DSP::INT_DSP);
    return m_last_mail;
  }
  u32 Peek() const { return m_pending_mails.empty() ? (m_last_mail & 0x7fffffffu) : m_pending_mails.front().first; }
  void ClearPending() { m_pending_mails.clear(); }
private:
  DSP::DSPManager& m_dsp; std::deque<std::pair<u32, bool>> m_pending_mails; u32 m_last_mail = 0;
};
class UCodeInterface;
class DSPHLE {
public:
  DSPHLE() : m_mail(m_system.GetDSP()) {}
  Core::System& GetSystem() { return m_system; }
  CMailHandler& AccessMailHandler() { return m_mail; }
  void SetUCode(u32 crc);
  void SwapUCode(u32 crc) { SetUCode(crc); }
  Core::System m_system; CMailHandler m_mail; std::unique_ptr<UCodeInterface> m_ucode, m_retired; u32 m_crc = 0xffffffffu; bool m_known = true;
};
class ZeldaUCode;
}  // namespace DSP::HLE

namespace DSP::HLE {
#define UCODE_ROM 0x00000000
#define UCODE_INIT_AUDIO_SYSTEM 0x00000001
#define UCODE_NULL 0xFFFFFFFF
class UCodeInterface {
public:
  UCodeInterface(DSPHLE* dsphle, u32 crc) : m_mail_handler(dsphle->AccessMailHandler()), m_dsphle(dsphle), m_crc(crc) {}
  virtual ~UCodeInterface() = default;
  virtual void Initialize() = 0;
  virtual void HandleMail(u32 mail) = 0;
  virtual void Update() = 0;
  virtual void DoState(PointerWrap& p) = 0;
protected:
  void PrepareBootUCode(u32 mail);
  bool NeedsResumeMail() { if (m_needs_resume_mail) { m_needs_resume_mail = false; return true; } return false; }
  void DoStateShared(PointerWrap&) {}
  CMailHandler& m_mail_handler;
  static constexpr u32 TASK_MAIL_MASK = 0xFFFF'0000;
  static constexpr u32 TASK_MAIL_TO_CPU = 0xDCD1'0000;
  static constexpr u32 DSP_INIT = TASK_MAIL_TO_CPU | 0x0000;
  static constexpr u32 DSP_RESUME = TASK_MAIL_TO_CPU | 0x0001;
  static constexpr u32 DSP_YIELD = TASK_MAIL_TO_CPU | 0x0002;
  static constexpr u32 DSP_DONE = TASK_MAIL_TO_CPU | 0x0003;
  static constexpr u32 DSP_SYNC = TASK_MAIL_TO_CPU | 0x0004;
  static constexpr u32 DSP_FRAME_END = TASK_MAIL_TO_CPU | 0x0005;
  static constexpr u32 TASK_MAIL_TO_DSP = 0xCDD1'0000;
  static constexpr u32 MAIL_RESUME = TASK_MAIL_TO_DSP | 0x0000;
  static constexpr u32 MAIL_NEW_UCODE = TASK_MAIL_TO_DSP | 0x0001;
  static constexpr u32 MAIL_RESET = TASK_MAIL_TO_DSP | 0x0002;
  static constexpr u32 MAIL_CONTINUE = TASK_MAIL_TO_DSP | 0x0003;
  bool m_upload_setup_in_progress = false;
  DSPHLE* m_dsphle;
  u32 m_crc;
private:
  struct NextUCodeInfo { u32 mram_dest_addr; u16 mram_size; u16 mram_dram_addr; u32 iram_mram_addr; u16 iram_size; u16 iram_dest; u16 iram_startpc; u32 dram_mram_addr; u16 dram_size; u16 dram_dest; };
  NextUCodeInfo m_next_ucode{};
  int m_next_ucode_steps = 0;
  bool m_needs_resume_mail = false;
};
// UCodes.cpp
void UCodeInterface::PrepareBootUCode(u32 mail) {
  switch (m_next_ucode_steps) {
  case 0: m_next_ucode.mram_dest_addr = mail; break;
  case 1: m_next_ucode.mram_size = mail & 0xffff; break;
  case 2: m_next_ucode.mram_dram_addr = mail & 0xffff; break;
  case 3: m_next_ucode.iram_mram_addr = mail; break;
  case 4: m_next_ucode.iram_size = mail & 0xffff; break;
  case 5: m_next_ucode.iram_dest = mail & 0xffff; break;
  case 6: m_next_ucode.iram_startpc = mail & 0xffff; break;
  case 7: m_next_ucode.dram_mram_addr = mail; break;
  case 8: m_next_ucode.dram_size = mail & 0xffff; break;
  case 9: m_next_ucode.dram_dest = mail & 0xffff; break;
  }
  m_next_ucode_steps++;
  if (m_next_ucode_steps == 10) {
    m_next_ucode_steps = 0; m_needs_resume_mail = true; m_upload_setup_in_progress = false;
    const u8* pointer = m_dsphle->GetSystem().GetMemory().GetPointerForRange(m_next_ucode.iram_mram_addr, m_next_ucode.iram_size);
    const u32 ector_crc = pointer ? Common::HashEctor(pointer, m_next_ucode.iram_size) : 0;
    m_dsphle->SwapUCode(ector_crc);
  }
}
// ROM.cpp
class ROMUCode final : public UCodeInterface {
public:
  ROMUCode(DSPHLE* dsphle, u32 crc) : UCodeInterface(dsphle, crc) {}
  void Initialize() override { m_mail_handler.PushMail(0x8071FEED); }
  void Update() override {}
  void DoState(PointerWrap&) override {}
  void HandleMail(u32 mail) override {
    if (m_next_parameter == 0) {
      if ((mail & 0xFFFF0000) != 0x80F30000) m_mail_handler.PushMail(0xFEEE0000 | (mail & 0xFFFF));
      else m_next_parameter = mail;
    } else {
      switch (m_next_parameter) {
      case 0x80F3A001: m_ram_address = mail; break;
      case 0x80F3A002: m_length = mail & 0xffff; break;
      case 0x80F3B002: break;
      case 0x80F3C002: break;
      case 0x80F3D001: { const u8* p = m_dsphle->GetSystem().GetMemory().GetPointerForRange(m_ram_address, m_length);
                         m_next_parameter = 0; m_dsphle->SetUCode(p ? Common::HashEctor(p, m_length) : 0); return; }
      default: break;
      }
      m_next_parameter = 0;
    }
  }
private:
  u32 m_ram_address = 0, m_length = 0, m_next_parameter = 0;
};
}  // namespace DSP::HLE
// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later











namespace DSP::HLE
{
class DSPHLE;

class ZeldaAudioRenderer
{
public:
  explicit ZeldaAudioRenderer(Core::System& system);
  ZeldaAudioRenderer(const ZeldaAudioRenderer&) = delete;
  ZeldaAudioRenderer(ZeldaAudioRenderer&&) = delete;
  ZeldaAudioRenderer& operator=(const ZeldaAudioRenderer&) = delete;
  ZeldaAudioRenderer& operator=(ZeldaAudioRenderer&&) = delete;
  ~ZeldaAudioRenderer();

  void PrepareFrame();
  void AddVoice(u16 voice_id);
  void FinalizeFrame();

  void SetFlags(u32 flags) { m_flags = flags; }
  void SetSineTable(std::array<s16, 0x80>&& sine_table) { m_sine_table = sine_table; }
  void SetConstPatterns(std::array<s16, 0x100>&& patterns) { m_const_patterns = patterns; }
  void SetResamplingCoeffs(std::array<s16, 0x100>&& coeffs) { m_resampling_coeffs = coeffs; }
  void SetAfcCoeffs(std::array<s16, 0x20>&& coeffs) { m_afc_coeffs = coeffs; }
  void SetVPBBaseAddress(u32 addr) { m_vpb_base_addr = addr; }
  void SetReverbPBBaseAddress(u32 addr) { m_reverb_pb_base_addr = addr; }
  void SetOutputVolume(u16 volume) { m_output_volume = volume; }
  void SetOutputLeftBufferAddr(u32 addr) { m_output_lbuf_addr = addr; }
  void SetOutputRightBufferAddr(u32 addr) { m_output_rbuf_addr = addr; }
  void SetARAMBaseAddr(u32 addr) { m_aram_base_addr = addr; }
  void DoState(PointerWrap& p);

private:
  struct VPB;

  // See Zelda.cpp for the list of possible flags.
  u32 m_flags;

  // Utility functions for audio operations.

  // Apply volume to a buffer. The volume is a fixed point integer, usually
  // 1.15 or 4.12 in the DAC UCode.
  template <size_t N, size_t B>
  static void ApplyVolumeInPlace(std::array<s16, N>* buf, u16 vol)
  {
    for (size_t i = 0; i < N; ++i)
    {
      s32 tmp = (u32)(*buf)[i] * (u32)vol;
      tmp >>= 16 - B;

      (*buf)[i] = (s16)std::clamp(tmp, -0x8000, 0x7FFF);
    }
  }
  template <size_t N>
  void ApplyVolumeInPlace_1_15(std::array<s16, N>* buf, u16 vol)
  {
    ApplyVolumeInPlace<N, 1>(buf, vol);
  }
  template <size_t N>
  void ApplyVolumeInPlace_4_12(std::array<s16, N>* buf, u16 vol)
  {
    ApplyVolumeInPlace<N, 4>(buf, vol);
  }

  // Mixes two buffers together while applying a volume to one of them. The
  // volume ramps up/down in N steps using the provided step delta value.
  //
  // Note: On a real GC, the stepping happens in 32 steps instead. But hey,
  // we can do better here with very low risk. Why not? :)
  template <size_t N>
  static s32 AddBuffersWithVolumeRamp(std::array<s16, N>* dst, const std::array<s16, N>& src,
                                      s32 vol, s32 step)
  {
    if (!vol && !step)
      return vol;

    for (size_t i = 0; i < N; ++i)
    {
      (*dst)[i] += ((vol >> 16) * src[i]) >> 16;
      vol += step;
    }

    return vol;
  }

  // Does not use std::array because it needs to be able to process partial
  // buffers. Volume is in 1.15 format.
  static void AddBuffersWithVolume(s16* dst, const s16* src, size_t count, u16 vol)
  {
    while (count--)
    {
      s32 vol_src = ((s32)*src++ * (s32)vol) >> 15;
      *dst++ += std::clamp(vol_src, -0x8000, 0x7FFF);
    }
  }

  // Whether the frame needs to be prepared or not.
  bool m_prepared = false;

  // MRAM addresses where output samples should be copied.
  u32 m_output_lbuf_addr = 0;
  u32 m_output_rbuf_addr = 0;

  // Output volume applied to buffers before being uploaded to RAM.
  u16 m_output_volume = 0;

  // Mixing buffers.
  typedef std::array<s16, 0x50> MixingBuffer;
  MixingBuffer m_buf_front_left{};
  MixingBuffer m_buf_front_right{};
  MixingBuffer m_buf_back_left{};
  MixingBuffer m_buf_back_right{};
  MixingBuffer m_buf_front_left_reverb{};
  MixingBuffer m_buf_front_right_reverb{};
  MixingBuffer m_buf_back_left_reverb{};
  MixingBuffer m_buf_back_right_reverb{};
  MixingBuffer m_buf_unk0_reverb{};
  MixingBuffer m_buf_unk1_reverb{};
  MixingBuffer m_buf_unk0{};
  MixingBuffer m_buf_unk1{};
  MixingBuffer m_buf_unk2{};

  // Maps a buffer "ID" (really, their address in the DSP DRAM...) to our
  // buffers. Returns nullptr if no match is found.
  MixingBuffer* BufferForID(u16 buffer_id);

  // Base address where VPBs are stored linearly in RAM.
  u32 m_vpb_base_addr;
  void FetchVPB(u16 voice_id, VPB* vpb);
  void StoreVPB(u16 voice_id, VPB* vpb);

  // Sine table transferred from MRAM. Contains sin(x) values for x in
  // [0.0;pi/4] (sin(x) in [1.0;0.0]), in 1.15 fixed format.
  std::array<s16, 0x80> m_sine_table{};

  // Const patterns used for some voice samples source. 4 x 0x40 samples.
  std::array<s16, 0x100> m_const_patterns{};

  // Fills up a buffer with the input samples for a voice, represented by its
  // VPB.
  void LoadInputSamples(MixingBuffer* buffer, VPB* vpb);

  // Raw samples (pre-resampling) that need to be generated to result in 0x50
  // post-resampling input samples.
  static u16 NeededRawSamplesCount(const VPB& vpb);

  // Resamples raw samples to 0x50 input samples, using the resampling ratio
  // and current position information from the VPB.
  void Resample(VPB* vpb, const s16* src, MixingBuffer* dst);

  // Coefficients used for resampling.
  std::array<s16, 0x100> m_resampling_coeffs{};

  // On the Wii, base address of the MRAM or ExRAM region replacing ARAM.
  u32 m_aram_base_addr = 0;

  // Downloads PCM encoded samples from ARAM. Handles looping and other
  // parameters appropriately.
  template <typename T>
  void DownloadPCMSamplesFromARAM(s16* dst, VPB* vpb, u16 requested_samples_count);

  // Downloads AFC encoded samples from ARAM and decode them. Handles looping
  // and other parameters appropriately.
  void DownloadAFCSamplesFromARAM(s16* dst, VPB* vpb, u16 requested_samples_count);
  void DecodeAFC(VPB* vpb, s16* dst, size_t block_count);
  std::array<s16, 0x20> m_afc_coeffs{};

  // Downloads samples from MRAM while handling appropriate length / looping
  // behavior.
  void DownloadRawSamplesFromMRAM(s16* dst, VPB* vpb, u16 requested_samples_count);

  static void ApplyLowPassFilter(MixingBuffer* buf, VPB* vpb);
  static void ApplyBiquadFilter(MixingBuffer* buf, VPB* vpb);

  // Applies the reverb effect to Dolby mixed voices based on a set of
  // per-buffer parameters. Is called twice: once before frame rendering and
  // once after.
  void ApplyReverb(bool post_rendering);
  std::array<u16, 4> m_reverb_pb_frames_count{};
  std::array<s16, 8> m_buf_unk0_reverb_last8{};
  std::array<s16, 8> m_buf_unk1_reverb_last8{};
  std::array<s16, 8> m_buf_front_left_reverb_last8{};
  std::array<s16, 8> m_buf_front_right_reverb_last8{};
  u32 m_reverb_pb_base_addr = 0;

  Core::System& m_system;
};

class ZeldaUCode final : public UCodeInterface
{
public:
  ZeldaUCode(DSPHLE* dsphle, u32 crc);

  void Initialize() override;
  void HandleMail(u32 mail) override;
  void Update() override;

  void DoState(PointerWrap& p) override;

private:
  // Flags that alter the behavior of the UCode. See Zelda.cpp for complete
  // list and explanation.
  u32 m_flags;

  // Different mail handlers for different protocols.
  void HandleMailDefault(u32 mail);
  void HandleMailLight(u32 mail);

  // UCode state machine. The control flow in the Zelda UCode family is quite
  // complex, using interrupt handlers heavily to handle incoming messages
  // which, depending on the type, get handled immediately or are queued in a
  // command buffer. In this implementation, the synchronous+interrupts flow
  // of the original DSP implementation is rewritten in an asynchronous/coro
  // + state machine style. It is less readable, but the best we can do given
  // our constraints.
  enum class MailState : u32
  {
    WAITING,
    RENDERING,
    WRITING_CMD,
    HALTED,
  };
  MailState m_mail_current_state = MailState::WAITING;
  u32 m_mail_expected_cmd_mails = 0;

  // Utility function to set the current state. Useful for debugging and
  // logging as a hook point.
  void SetMailState(MailState new_state);

  // Voice synchronization / audio rendering flow control. When rendering an
  // audio frame, only voices up to max_voice_id will be rendered until a
  // sync mail arrives, increasing the value of max_voice_id. Additionally,
  // these sync mails contain 16 bit values that are used as bitfields to
  // control voice skipping on a voice per voice level.
  u32 m_sync_max_voice_id = 0;
  std::array<u16, 256> m_sync_voice_skip_flags{};
  bool m_sync_flags_second_half = false;

  // Command buffer (circular queue with r/w indices). Filled by HandleMail
  // when the state machine is in WRITING_CMD state. Commands get executed
  // when entering WAITING state and we are not rendering audio.
  std::array<u32, 64> m_cmd_buffer{};
  u32 m_read_offset = 0;
  u32 m_write_offset = 0;
  u32 m_pending_commands_count = 0;
  bool m_cmd_can_execute = true;

  // Reads a 32 bit value from the command buffer. Advances the read pointer.
  u32 Read32();

  // Writes a 32 bit value to the command buffer. Advances the write pointer.
  void Write32(u32 val);

  // Tries to run as many commands as possible until either the command
  // buffer is empty (pending_commands == 0) or we reached a long lived
  // command that needs to hijack the mail control flow.
  //
  // Might change the current state to indicate crashy commands.
  void RunPendingCommands();

  // Sends the two mails from DSP to CPU to ack the command execution.
  enum class CommandAck : u32
  {
    STANDARD,
    DONE_RENDERING,
  };
  void SendCommandAck(CommandAck ack_type, u16 sync_value);

  // Audio rendering flow control state.
  u32 m_rendering_requested_frames = 0;
  u16 m_rendering_voices_per_frame = 0;
  u32 m_rendering_curr_frame = 0;
  u32 m_rendering_curr_voice = 0;

  bool RenderingInProgress() const
  {
    return m_rendering_curr_frame != m_rendering_requested_frames;
  }
  void RenderAudio();

  // Main object handling audio rendering logic and state.
  ZeldaAudioRenderer m_renderer;
};
}  // namespace DSP::HLE
// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later




















namespace DSP::HLE
{
// Uncomment this to have a strict version of the HLE implementation, which
// PanicAlerts on recoverable unknown behaviors instead of silently ignoring
// them.  Recommended for development.
// #define STRICT_ZELDA_HLE 1

// These flags modify the behavior of the HLE implementation based on the UCode
// version. When introducing a new flag, please recheck the behavior of each
// UCode version.
enum ZeldaUCodeFlag
{
  // UCode for Wii where no ARAM is present. Instead of using ARAM, DMAs from
  // MRAM are used to transfer sound data.
  NO_ARAM = 0x00000001,

  // Multiply by two the computed Dolby positional volumes. Some UCodes do
  // not do that (Zelda TWW for example), others do (Zelda TP, SMG).
  MAKE_DOLBY_LOUDER = 0x00000002,

  // Light version of the UCode: no Dolby mixing, different synchronization
  // protocol, etc.
  LIGHT_PROTOCOL = 0x00000004,

  // If set, only consider 4 of the 6 non-Dolby mixing outputs. Early
  // versions of the Zelda UCode only had 4.
  FOUR_MIXING_DESTS = 0x00000008,

  // Handle smaller VPBs that are missing their 0x40-0x80 area. Very early
  // versions of the Zelda UCode used 0x80 sized VPBs.
  TINY_VPB = 0x00000010,

  // If set, interpret non-Dolby mixing parameters as step/current volume
  // instead of target/current volume.
  VOLUME_EXPLICIT_STEP = 0x00000020,

  // If set, handle synchronization per-frame instead of per-16-voices.
  SYNC_PER_FRAME = 0x00000040,

  // If set, does not support command 0D. TODO: rename.
  NO_CMD_0D = 0x00000080,

  // If set, command 0C is used for GBA crypto. This was used before the GBA
  // UCode and UCode switching was available.
  SUPPORTS_GBA_CRYPTO = 0x00000100,

  // If set, command 0C is used for an unknown purpose. TODO: rename.
  WEIRD_CMD_0C = 0x00000200,

  // If set, command 0D (unknown purpose) is combined with the render command,
  // which as such takes two more command arguments. TODO: rename.
  COMBINED_CMD_0D = 0x00000400,
};

static const std::map<u32, u32> UCODE_FLAGS = {
    // GameCube IPL/BIOS, NTSC.
    {0x24B22038, LIGHT_PROTOCOL | FOUR_MIXING_DESTS | TINY_VPB | VOLUME_EXPLICIT_STEP | NO_CMD_0D |
                     WEIRD_CMD_0C},
    // GameCube IPL/BIOS, PAL.
    {0x6BA3B3EA, LIGHT_PROTOCOL | FOUR_MIXING_DESTS | NO_CMD_0D},
    // Pikmin 1 GC NTSC Demo.
    {0xDF059F68, LIGHT_PROTOCOL | NO_CMD_0D | SUPPORTS_GBA_CRYPTO},
    // Pikmin 1 GC NTSC.
    // Animal Crossing.
    {0x4BE6A5CB, LIGHT_PROTOCOL | NO_CMD_0D | SUPPORTS_GBA_CRYPTO},
    // Luigi's Mansion.
    {0x42F64AC4, LIGHT_PROTOCOL | NO_CMD_0D | WEIRD_CMD_0C},
    // Pikmin 1 GC PAL.
    {0x267FD05A, SYNC_PER_FRAME | NO_CMD_0D},
    // Super Mario Sunshine.
    {0x56D36052, SYNC_PER_FRAME | NO_CMD_0D},
    // The Legend of Zelda: The Wind Waker.
    {0x86840740, 0},
    // The Legend of Zelda: Collector's Edition (except Wind Waker).
    // The Legend of Zelda: Four Swords Adventures.
    // Mario Kart: Double Dash.
    // Pikmin 2 GC NTSC.
    {0x2FCDF1EC, MAKE_DOLBY_LOUDER},
    // The Legend of Zelda: Twilight Princess / GC.
    // Donkey Kong Jungle Beat GC.
    //
    // TODO: These do additional filtering at frame rendering time. We don't
    // implement this yet.
    {0x6CA33A6D, MAKE_DOLBY_LOUDER | COMBINED_CMD_0D},
    // The Legend of Zelda: Twilight Princess / Wii.
    // Link's Crossbow Training.
    {0x6C3F6F94, NO_ARAM | MAKE_DOLBY_LOUDER | COMBINED_CMD_0D},
    // Super Mario Galaxy.
    // Super Mario Galaxy 2.
    // Donkey Kong Jungle Beat Wii.
    {0xD643001F, NO_ARAM | MAKE_DOLBY_LOUDER | COMBINED_CMD_0D},
    // Pikmin 1 New Play Control.
    {0xB7EB9A9C, NO_ARAM | MAKE_DOLBY_LOUDER | COMBINED_CMD_0D},
    // Pikmin 2 New Play Control.
    {0xEAEB38CC, NO_ARAM | MAKE_DOLBY_LOUDER | COMBINED_CMD_0D},
};

ZeldaUCode::ZeldaUCode(DSPHLE* dsphle, u32 crc)
    : UCodeInterface(dsphle, crc), m_renderer(dsphle->GetSystem())
{
  auto it = UCODE_FLAGS.find(crc);
  if (it == UCODE_FLAGS.end())
    PanicAlertFmt("No flags definition found for Zelda CRC {:08x}", crc);

  m_flags = it->second;
  m_renderer.SetFlags(m_flags);

  INFO_LOG_FMT(DSPHLE, "Zelda UCode loaded, crc={:08x}, flags={:08x}", crc, m_flags);
}

void ZeldaUCode::Initialize()
{
  if (m_flags & LIGHT_PROTOCOL)
  {
    m_mail_handler.PushMail(0x88881111);
  }
  else
  {
    m_mail_handler.PushMail(DSP_INIT, true);
    m_mail_handler.PushMail(0xF3551111);  // handshake
  }
}

void ZeldaUCode::Update()
{
  if (NeedsResumeMail())
  {
    m_mail_handler.PushMail(DSP_RESUME, true);
  }
}

void ZeldaUCode::DoState(PointerWrap& p)
{
  p.Do(m_flags);
  p.Do(m_mail_current_state);
  p.Do(m_mail_expected_cmd_mails);

  p.Do(m_sync_max_voice_id);
  p.Do(m_sync_voice_skip_flags);
  p.Do(m_sync_flags_second_half);

  p.Do(m_cmd_buffer);
  p.Do(m_read_offset);
  p.Do(m_write_offset);
  p.Do(m_pending_commands_count);
  p.Do(m_cmd_can_execute);

  p.Do(m_rendering_requested_frames);
  p.Do(m_rendering_voices_per_frame);
  p.Do(m_rendering_curr_frame);
  p.Do(m_rendering_curr_voice);

  m_renderer.DoState(p);

  DoStateShared(p);
}

void ZeldaUCode::HandleMail(u32 mail)
{
  if (m_upload_setup_in_progress)  // evaluated first!
  {
    PrepareBootUCode(mail);
    return;
  }

  if (m_flags & LIGHT_PROTOCOL)
    HandleMailLight(mail);
  else
    HandleMailDefault(mail);
}

void ZeldaUCode::HandleMailDefault(u32 mail)
{
  switch (m_mail_current_state)
  {
  case MailState::WAITING:
    if (mail & 0x80000000)
    {
      if ((mail & TASK_MAIL_MASK) != TASK_MAIL_TO_DSP)
      {
        WARN_LOG_FMT(DSPHLE, "Received rendering end mail without prefix CDD1: {:08x}", mail);
        mail = TASK_MAIL_TO_DSP | (mail & ~TASK_MAIL_MASK);
        // The actual uCode does not check for the CDD1 prefix.
      }

      switch (mail)
      {
      case MAIL_NEW_UCODE:
        m_cmd_can_execute = true;
        RunPendingCommands();
        NOTICE_LOG_FMT(DSPHLE, "UCode being replaced.");
        m_upload_setup_in_progress = true;
        SetMailState(MailState::WAITING);
        break;

      case MAIL_RESET:
        NOTICE_LOG_FMT(DSPHLE, "UCode being rebooted to ROM.");
        SetMailState(MailState::HALTED);
        m_dsphle->SetUCode(UCODE_ROM);
        break;

      case MAIL_CONTINUE:
        m_cmd_can_execute = true;
        RunPendingCommands();
        break;

      default:
        NOTICE_LOG_FMT(DSPHLE, "Unknown end rendering action. Halting.");
        [[fallthrough]];
      case MAIL_RESUME:
        NOTICE_LOG_FMT(DSPHLE, "UCode asked to halt. Stopping any processing.");
        SetMailState(MailState::HALTED);
        break;
      }
    }
    else if (!(mail & 0xFFFF))
    {
      if (RenderingInProgress())
      {
        SetMailState(MailState::RENDERING);
      }
      else
      {
        NOTICE_LOG_FMT(DSPHLE,
                       "Sync mail ({:08x}) received when rendering was not active. Halting.", mail);
        SetMailState(MailState::HALTED);
      }
    }
    else
    {
      SetMailState(MailState::WRITING_CMD);
      m_mail_expected_cmd_mails = mail & 0xFFFF;
    }
    break;

  case MailState::RENDERING:
    if (m_flags & SYNC_PER_FRAME)
    {
      int base = m_sync_flags_second_half ? 2 : 0;
      m_sync_voice_skip_flags[base] = mail >> 16;
      m_sync_voice_skip_flags[base + 1] = mail & 0xFFFF;

      if (m_sync_flags_second_half)
        m_sync_max_voice_id = 0xFFFF;

      RenderAudio();
      if (m_sync_flags_second_half)
        SetMailState(MailState::WAITING);
      m_sync_flags_second_half = !m_sync_flags_second_half;
    }
    else
    {
      m_sync_max_voice_id = (((mail >> 16) & 0xF) + 1) << 4;
      m_sync_voice_skip_flags[(mail >> 16) & 0xFF] = mail & 0xFFFF;
      RenderAudio();
      SetMailState(MailState::WAITING);
    }
    break;

  case MailState::WRITING_CMD:
    Write32(mail);

    if (--m_mail_expected_cmd_mails == 0)
    {
      m_pending_commands_count += 1;
      SetMailState(MailState::WAITING);
      RunPendingCommands();
    }
    break;

  case MailState::HALTED:
    WARN_LOG_FMT(DSPHLE, "Received mail {:08x} while we're halted.", mail);
    break;
  }
}

void ZeldaUCode::HandleMailLight(u32 mail)
{
  bool add_command = true;

  switch (m_mail_current_state)
  {
  case MailState::WAITING:
    if ((mail & 0x80000000) == 0)
      PanicAlertFmt("Mail received in waiting state has MSB=0: {:08x}", mail);

    // Start of a command. We have to hardcode the number of mails required
    // for each command - the alternative is to rewrite command handling as
    // an asynchronous procedure, and we wouldn't want that, would we?
    Write32(mail);

    switch ((mail >> 24) & 0x7F)
    {
    case 0x00:
      m_mail_expected_cmd_mails = 0;
      break;
    case 0x01:
      m_mail_expected_cmd_mails = 4;
      break;
    case 0x02:
      m_mail_expected_cmd_mails = 2;
      break;
    // Doesn't even register as a command, just rejumps to the dispatcher.
    // TODO: That's true on 0x4BE6A5CB and 0x42F64AC4, what about others?
    case 0x03:
      add_command = false;
      break;
    case 0x0C:
      if (m_flags & SUPPORTS_GBA_CRYPTO)
        m_mail_expected_cmd_mails = 1;
      else if (m_flags & WEIRD_CMD_0C)
        m_mail_expected_cmd_mails = 2;
      else
        m_mail_expected_cmd_mails = 0;
      break;

    default:
      PanicAlertFmt("Received unknown command in light protocol: {:08x}", mail);
      break;
    }
    if (m_mail_expected_cmd_mails)
    {
      SetMailState(MailState::WRITING_CMD);
    }
    else if (add_command)
    {
      m_pending_commands_count += 1;
      RunPendingCommands();
    }
    break;

  case MailState::WRITING_CMD:
    Write32(mail);
    if (--m_mail_expected_cmd_mails == 0)
    {
      m_pending_commands_count += 1;
      SetMailState(MailState::WAITING);
      RunPendingCommands();
    }
    break;

  case MailState::RENDERING:
    if (mail != 0)
      PanicAlertFmt("Sync mail is not zero: {:08x}", mail);

    // No per-voice syncing in the light protocol.
    m_sync_max_voice_id = 0xFFFFFFFF;
    m_sync_voice_skip_flags.fill(0xFFFF);
    RenderAudio();
    m_dsphle->GetSystem().GetDSP().GenerateDSPInterruptFromDSPEmu(INT_DSP);
    break;

  case MailState::HALTED:
    WARN_LOG_FMT(DSPHLE, "Received mail {:08x} while we're halted.", mail);
    break;
  }
}

void ZeldaUCode::SetMailState(MailState new_state)
{
  m_mail_current_state = new_state;
}

u32 ZeldaUCode::Read32()
{
  if (m_read_offset == m_write_offset)
  {
    ERROR_LOG_FMT(DSPHLE, "Reading too many command params");
    return 0;
  }

  u32 res = m_cmd_buffer[m_read_offset];
  m_read_offset = (m_read_offset + 1) % (sizeof(m_cmd_buffer) / sizeof(u32));
  return res;
}

void ZeldaUCode::Write32(u32 val)
{
  m_cmd_buffer[m_write_offset] = val;
  m_write_offset = (m_write_offset + 1) % (sizeof(m_cmd_buffer) / sizeof(u32));
}

void ZeldaUCode::RunPendingCommands()
{
  if (RenderingInProgress() || !m_cmd_can_execute)
  {
    // No commands can be ran while audio rendering is in progress or
    // waiting for an ACK.
    return;
  }

  while (m_pending_commands_count)
  {
    const u32 cmd_mail = Read32();
    if ((cmd_mail & 0x80000000) == 0)
      continue;

    const u32 command = (cmd_mail >> 24) & 0x7f;
    const u32 sync = cmd_mail >> 16;
    const u32 extra_data = cmd_mail & 0xFFFF;

    m_pending_commands_count--;

    switch (command)
    {
    case 0x00:
    case 0x0A:  // not a NOP in the NTSC IPL ucode but seems unused
    case 0x0B:  // not a NOP in both IPL ucodes but seems unused
    case 0x0F:
      // NOP commands. Log anyway in case we encounter a new version
      // where these are not NOPs anymore.
      NOTICE_LOG_FMT(DSPHLE, "Received a NOP command: {}", command);
      SendCommandAck(CommandAck::STANDARD, sync);
      break;

    case 0x03:
      // NOP on standard protocol but shouldn't ever happen on light protocol
      // since it's going directly back to the dispatcher with no ack.
      if (m_flags & LIGHT_PROTOCOL)
      {
        PanicAlertFmt("Received a 03 command on light protocol.");
        break;
      }
      SendCommandAck(CommandAck::STANDARD, sync);
      break;

    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07:
    case 0x08:
    case 0x09:
      // Commands that crash the DAC UCode on non-light protocols. Log and
      // enter HALTED mode.
      //
      // TODO: These are not crashes on light protocol, however I've never seen
      // them used so far.
      NOTICE_LOG_FMT(DSPHLE, "Received a crashy command: {}", command);
      SetMailState(MailState::HALTED);
      return;

    // Command 01: Setup/initialization command. Provides the address to
    // voice parameter blocks (VPBs) as well as some array of coefficients
    // used for mixing.
    case 0x01:
    {
      m_rendering_voices_per_frame = extra_data;

      m_renderer.SetVPBBaseAddress(Read32());

      auto& memory = m_dsphle->GetSystem().GetMemory();
      u32 address = Read32();

      std::array<s16, 0x100> resampling_coeffs{};
      memory.CopyFromEmuSwapped(resampling_coeffs.data(), address, sizeof(resampling_coeffs));
      m_renderer.SetResamplingCoeffs(std::move(resampling_coeffs));

      std::array<s16, 0x100> const_patterns{};
      memory.CopyFromEmuSwapped(const_patterns.data(), address + 0x200, sizeof(const_patterns));
      m_renderer.SetConstPatterns(std::move(const_patterns));

      // The sine table is only used for Dolby mixing
      // which the light protocol doesn't support.
      if ((m_flags & LIGHT_PROTOCOL) == 0)
      {
        std::array<s16, 0x80> sine_table{};
        memory.CopyFromEmuSwapped(sine_table.data(), address + 0x400, sizeof(sine_table));
        m_renderer.SetSineTable(std::move(sine_table));
      }

      std::array<s16, 0x20> afc_coeffs{};
      memory.CopyFromEmuSwapped(afc_coeffs.data(), Read32(), sizeof(afc_coeffs));
      m_renderer.SetAfcCoeffs(std::move(afc_coeffs));

      m_renderer.SetReverbPBBaseAddress(Read32());

      SendCommandAck(CommandAck::STANDARD, sync);
      break;
    }

    // Command 02: starts audio processing. NOTE: this handler uses return,
    // not break. This is because it hijacks the mail control flow and
    // stops processing of further commands until audio processing is done.
    case 0x02:
      m_rendering_requested_frames = (cmd_mail >> 16) & 0xFF;
      m_renderer.SetOutputVolume(cmd_mail & 0xFFFF);
      m_renderer.SetOutputLeftBufferAddr(Read32());
      m_renderer.SetOutputRightBufferAddr(Read32());

      if (m_flags & COMBINED_CMD_0D)
      {
        // Ignore the two values which are equivalent to arguments passed to
        // command 0D.
        // Used by Pikmin 1 Wii.
        Read32();
        Read32();
      }

      m_rendering_curr_frame = 0;
      m_rendering_curr_voice = 0;

      if (m_flags & LIGHT_PROTOCOL)
      {
        SendCommandAck(CommandAck::STANDARD, m_rendering_requested_frames);
        SetMailState(MailState::RENDERING);
      }
      else
      {
        RenderAudio();
      }
      return;

    // Command 0C: used for multiple purpose depending on the UCode version:
    // * IPL NTSC, Luigi's Mansion: TODO (unknown as of now).
    // * Pikmin/AC: GBA crypto.
    // * SMS and onwards: NOP.
    case 0x0C:
      if (m_flags & SUPPORTS_GBA_CRYPTO)
      {
        (void)Read32();   /* gc2pc: GBA link crypto is not supported */
      }
      else if (m_flags & WEIRD_CMD_0C)
      {
        // TODO
        { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CMDPARAMS") != nullptr; if (!off) { const u32 a = Read32(), b = Read32(); (void)a; (void)b; } }   /* T99z27 gc2pc_cmdparams: see command 0D */
        NOTICE_LOG_FMT(DSPHLE, "Received an unhandled 0C command, params: {:08x} {:08x}", 0, 0);
      }
      else
      {
        WARN_LOG_FMT(DSPHLE, "Received a NOP 0C command. Flags={:08x}", m_flags);
      }
      SendCommandAck(CommandAck::STANDARD, sync);
      break;

    // Command 0D: TODO: find a name and implement.
    // Used by Wind Waker.
    case 0x0D:
      if (m_flags & NO_CMD_0D)
      {
        WARN_LOG_FMT(DSPHLE, "Received a 0D command which is NOP'd on this UCode.");
        SendCommandAck(CommandAck::STANDARD, sync);
        break;
      }

      /* T99z27 gc2pc_cmdparams (The Wind Waker: no sound at all, Test 153).  Dolphin reads command 0D's parameter inside its log call;
       * here the log macros are empty, so the parameter was never read.  It stayed in the command buffer and was taken as the next
       * command: the frame-render command (02) after it was never run, the sync mails found no rendering in progress and the ucode
       * halted (rig trace: "CMD0D" then "NOP command" with sync 803e = the parameter 803ea5e0).  The same for command 0C's two
       * parameters (Luigi's Mansion, the IPL).  GC2PC_NO_CMDPARAMS=1: as before. */
      { static int off = -1; if (off < 0) off = getenv("GC2PC_NO_CMDPARAMS") != nullptr;
        if (!off) { const u32 p = Read32(); (void)p; } }
      WARN_LOG_FMT(DSPHLE, "CMD0D: {:08x}", 0);
      SendCommandAck(CommandAck::STANDARD, sync);
      break;

    // Command 0E: Sets the base address of the ARAM for Wii UCodes. Used
    // because the Wii does not have an ARAM, so it simulates it with MRAM
    // and DMAs.
    case 0x0E:
      if ((m_flags & NO_ARAM) == 0)
        PanicAlertFmt("Setting base ARAM addr on non Wii DAC.");
      m_renderer.SetARAMBaseAddr(Read32());
      SendCommandAck(CommandAck::STANDARD, sync);
      break;

    default:
      NOTICE_LOG_FMT(DSPHLE, "Received a non-existing command ({}), halting.", command);
      SetMailState(MailState::HALTED);
      return;
    }
  }
}

void ZeldaUCode::SendCommandAck(CommandAck ack_type, u16 sync_value)
{
  if (m_flags & LIGHT_PROTOCOL)
  {
    // The light protocol uses the address of the command handler in the
    // DSP code instead of the command id... go figure.
    // FIXME: LLE returns a different value
    sync_value = 2 * ((sync_value >> 8) & 0x7F) + 0x62;
    m_mail_handler.PushMail(0x80000000 | sync_value);
  }
  else
  {
    u32 ack_mail = 0;
    switch (ack_type)
    {
    case CommandAck::STANDARD:
      ack_mail = DSP_SYNC;
      break;
    case CommandAck::DONE_RENDERING:
      ack_mail = DSP_FRAME_END;
      break;
    }
    m_mail_handler.PushMail(ack_mail, true);

    if (ack_type == CommandAck::STANDARD)
      m_mail_handler.PushMail(0xF3550000 | sync_value);
  }
}

void ZeldaUCode::RenderAudio()
{
  if (!RenderingInProgress())
  {
    WARN_LOG_FMT(DSPHLE, "Trying to render audio while no rendering should be happening.");
    return;
  }

  while (m_rendering_curr_frame < m_rendering_requested_frames)
  {
    if (m_rendering_curr_voice == 0)
      m_renderer.PrepareFrame();

    // TODO: Find out the actual hardware behavior for the case where
    //       (m_rendering_voices_per_frame >> 4) >= m_sync_voice_skip_flags.size()
    const u16 number_of_voices = std::min(m_rendering_voices_per_frame,
                                          static_cast<u16>(m_sync_voice_skip_flags.size() << 4));
    while (m_rendering_curr_voice < number_of_voices)
    {
      // If we are not meant to render this voice yet, go back to message
      // processing.
      if (m_rendering_curr_voice >= m_sync_max_voice_id)
        return;

      // Test the sync flag for this voice, skip it if not set.
      u16 flags = m_sync_voice_skip_flags[m_rendering_curr_voice >> 4];
      u8 bit = 0xF - (m_rendering_curr_voice & 0xF);
      if (flags & (1 << bit))
        m_renderer.AddVoice(m_rendering_curr_voice);

      m_rendering_curr_voice++;
    }

    if (!(m_flags & LIGHT_PROTOCOL))
      SendCommandAck(CommandAck::STANDARD, 0xFF00 | m_rendering_curr_frame);

    m_renderer.FinalizeFrame();

    m_rendering_curr_voice = 0;
    m_sync_max_voice_id = 0;
    m_rendering_curr_frame++;
  }

  if (!(m_flags & LIGHT_PROTOCOL))
  {
    SendCommandAck(CommandAck::DONE_RENDERING, 0);
    m_cmd_can_execute = false;  // Block command execution until ACK is received.
  }
  else
  {
    SetMailState(MailState::WAITING);
  }
}

// Utility to define 32 bit accessors/modifiers methods based on two 16 bit
// fields named _l and _h.
#define DEFINE_32BIT_ACCESSOR(field_name, name)                                                    \
  u32 Get##name() const                                                                            \
  {                                                                                                \
    return (field_name##_h << 16) | field_name##_l;                                                \
  }                                                                                                \
  void Set##name(u32 v)                                                                            \
  {                                                                                                \
    field_name##_h = v >> 16;                                                                      \
    field_name##_l = v & 0xFFFF;                                                                   \
  }

#pragma pack(push, 1)
struct ZeldaAudioRenderer::VPB
{
  // If zero, skip processing this voice.
  u16 enabled;

  // If non zero, skip processing this voice.
  u16 done;

  // In 4.12 format. 1.0 (0x1000) means 0x50 raw samples from RAM/accelerator
  // will be "resampled" to 0x50 input samples. 2.0 (0x2000) means 2 raw
  // samples for one input samples. 0.5 (0x800) means one raw sample for 2
  // input samples.
  u16 resampling_ratio;

  u16 unk_03;

  // If non zero, reset some value in the VPB when processing it.
  u16 reset_vpb;

  // If non zero, tells PCM8/PCM16 sample sources that the end of the voice
  // has been reached and looping should be considered if enabled.
  u16 end_reached;

  // If non zero, input samples to this VPB will be the fixed value from
  // VPB[33] (constant_sample_value). This is used when a voice is being
  // terminated in order to force silence.
  u16 use_constant_sample;

  // Number of samples that should be saved in the VPB for processing during
  // future frames. Should be at most TODO.
  u16 samples_to_keep_count;

  // Channel mixing information. Each voice can be mixed to 6 different
  // channels, with separate volume information.
  //
  // Used only if VPB[2C] (use_dolby_volume) is not set. Otherwise, the
  // values from VPB[0x20:0x2C] are used to mix to all available channels.
  struct Channel
  {
    // Can be treated as an ID, but in the real world this is actually the
    // address in DRAM of a DSP buffer. The game passes that information to
    // the DSP, which means the game must know the memory layout of the DSP
    // UCode... that's terrible.
    u16 id;

    s16 target_volume;
    s16 current_volume;

    u16 unk;
  };
  Channel channels[6];

  u16 unk_20_28[0x8];

  // When using Dolby voice mixing (see VPB[2C] use_dolby_volume), the X
  // (left/right) and Y (front/back) coordinates of the sound. 0x00 is all
  // right/back, 0x7F is all left/front. Format is 0XXXXXXX0YYYYYYY.
  u16 dolby_voice_position;
  u8 GetDolbyVoiceX() const { return (dolby_voice_position >> 8) & 0x7F; }
  u8 GetDolbyVoiceY() const { return dolby_voice_position & 0x7F; }
  // How much reverbation to apply to the Dolby mixed voice. 0 is none,
  // 0x7FFF is the maximum value.
  s16 dolby_reverb_factor;

  // The volume for the 0x50 samples being mixed will ramp between current
  // and target. After the ramping is done, the current value is updated (to
  // match target, usually).
  s16 dolby_volume_current;
  s16 dolby_volume_target;

  // If non zero, use positional audio mixing. Instead of using the channels
  // information, use the 4 Dolby related VPB fields defined above.
  u16 use_dolby_volume;

  u16 unk_2D;
  u16 unk_2E;
  u16 unk_2F;

  // Fractional part of the current sample position, in 0.12 format (all
  // decimal part, 0x0800 = 0.5). The 4 top bits are unused.
  u16 current_pos_frac;

  u16 unk_31;

  // Number of remaining decoded AFC samples in the VPB internal buffer (see
  // VPB[0x58]) that haven't been output yet.
  u16 afc_remaining_decoded_samples;

  // Value used as the constant sample value if VPB[6] (use_constant_sample)
  // is set. Reset to the last sample value after each round of resampling.
  s16 constant_sample;

  // Current position in the voice. Not needed for accelerator based voice
  // types since the accelerator exposes a streaming based interface, but DMA
  // based voice types (PCM16_FROM_MRAM for example) require it to know where
  // to seek in the MRAM buffer.
  u16 current_position_h;
  u16 current_position_l;
  DEFINE_32BIT_ACCESSOR(current_position, CurrentPosition)

  // Number of samples that will be processed before the loop point of the
  // voice is reached. Maintained by the UCode and used by the game to
  // schedule some parameters updates.
  u16 samples_before_loop;

  u16 unk_37;

  // Current address used to stream samples for the ARAM sample source types.
  u16 current_aram_addr_h;
  u16 current_aram_addr_l;
  DEFINE_32BIT_ACCESSOR(current_aram_addr, CurrentARAMAddr)

  // Remaining number of samples to load before considering the voice
  // rendering complete and setting the done flag. Note that this is an
  // absolute value that does not take into account loops. If a loop of 100
  // samples is played 4 times, remaining_length will have decreased by 400.
  u16 remaining_length_h;
  u16 remaining_length_l;
  DEFINE_32BIT_ACCESSOR(remaining_length, RemainingLength)

  // Stores the last 4 resampled input samples after each frame, so that they
  // can be used for future linear interpolation.
  s16 resample_buffer[4];

  s16 variable_fir_history[20];

  // Biquad filter history.
  s16 biquad_xn1;
  s16 biquad_xn2;
  s16 biquad_yn1;
  s16 biquad_yn2;

  // Values from the last decoded AFC block. The last two values are
  // especially important since AFC decoding - as a variant of ADPCM -
  // requires the two latest sample values to be able to decode future
  // samples.
  s16 afc_remaining_samples[0x10];
  s16* AFCYN2() { return &afc_remaining_samples[0xE]; }
  s16* AFCYN1() { return &afc_remaining_samples[0xF]; }

  // Low-pass filter history.
  s16 low_pass_yn1;
  s16 low_pass_xn1;

  u16 unk_6A_80[0x80 - 0x6A];

  enum SamplesSourceType
  {
    // Simple square wave at 50% amplitude and frequency controlled via the
    // resampling ratio.
    SRC_SQUARE_WAVE = 0,
    // Simple saw wave at 100% amplitude and frequency controlled via the
    // resampling ratio.
    SRC_SAW_WAVE = 1,
    // Same "square" wave as SRC_SQUARE_WAVE but using a 0.25 duty cycle
    // instead of 0.5.
    SRC_SQUARE_WAVE_25PCT = 3,
    // Breaking the numerical ordering for these, but they are all related.
    // Simple pattern stored in the data downloaded by command 01. Playback
    // frequency is controlled by the resampling ratio.
    SRC_CONST_PATTERN_0 = 7,
    SRC_CONST_PATTERN_0_VARIABLE_STEP = 10,
    SRC_CONST_PATTERN_1 = 4,
    SRC_CONST_PATTERN_2 = 11,
    SRC_CONST_PATTERN_3 = 12,
    // Samples stored in ARAM at a rate of 16 samples/5 bytes, AFC encoded,
    // at an arbitrary sample rate (resampling is applied).
    SRC_AFC_LQ_FROM_ARAM = 5,
    // Samples stored in ARAM in PCM8 format, at an arbitrary sampling rate
    // (resampling is applied).
    SRC_PCM8_FROM_ARAM = 8,
    // Samples stored in ARAM at a rate of 16 samples/9 bytes, AFC encoded,
    // at an arbitrary sample rate (resampling is applied).
    SRC_AFC_HQ_FROM_ARAM = 9,
    // Samples stored in ARAM in PCM16 format, at an arbitrary sampling
    // rate (resampling is applied).
    SRC_PCM16_FROM_ARAM = 16,
    // Samples stored in MRAM at an arbitrary sample rate (resampling is
    // applied, unlike PCM16_FROM_MRAM_RAW).
    SRC_PCM16_FROM_MRAM = 33,
    // TODO: 2, 6
  };
  u16 samples_source_type;

  // If non zero, indicates that the sound should loop.
  u16 is_looping;

  // For AFC looping voices, the values of the last 2 samples before the
  // start of the loop, in order to be able to decode samples after looping.
  s16 loop_yn1;
  s16 loop_yn2;

  union
  {
    BitField<0, 5, u16> variable_fir_filter_size;
    BitField<5, 1, u16> enable_biquad_filter;
  };

  // If true, ramp down quickly to a volume of zero, and end the voice (by
  // setting VPB[1] done) when it reaches zero.
  u16 end_requested;

  u16 unk_86;
  u16 unk_87;

  // Base address used to download samples data after the loop point of the
  // voice has been reached.
  u16 loop_address_h;
  u16 loop_address_l;
  DEFINE_32BIT_ACCESSOR(loop_address, LoopAddress)

  // Offset (in number of raw samples) of the start of the loop area in the
  // voice. Note: some sample sources only use the _h part of this.
  //
  // TODO: rename to length? confusion with remaining_length...
  u16 loop_start_position_h;
  u16 loop_start_position_l;
  DEFINE_32BIT_ACCESSOR(loop_start_position, LoopStartPosition)

  // Base address used to download samples data before the loop point of the
  // voice has been reached.
  u16 base_address_h;
  u16 base_address_l;
  DEFINE_32BIT_ACCESSOR(base_address, BaseAddress)

  u16 unk_8E;
  u16 unk_8F;

  u16 variable_fir_coeffs[20];

  // Biquad filter coefficients.
  s16 biquad_bn1;
  s16 biquad_bn2;
  s16 biquad_an1;
  s16 biquad_an2;

  // Low-pass filter coefficient.
  u16 low_pass_coeff;

  u16 padding[0xC0];

  // These next two functions are terrible hacks used in order to support two
  // different VPB sizes.

  // Transforms from an NTSC-IPL type 0x80-sized VPB to a full size VPB.
  void Uncompress()
  {
    u16* words = (u16*)this;
    // RO part of the VPB is from 0x40-0x80 instead of 0x80-0xC0.
    for (int i = 0; i < 0x40; ++i)
    {
      words[0x80 + i] = words[0x40 + i];
      words[0x40 + i] = 0;
    }
    // AFC decoded samples are offset by 0x28.
    for (int i = 0; i < 0x10; ++i)
    {
      words[0x58 + i] = words[0x30 + i];
      words[0x30 + i] = 0;
    }
    // Most things are offset by 0x18 because no Dolby mixing.
    for (int i = 0; i < 0x18; ++i)
    {
      words[0x30 + i] = words[0x18 + i];
      words[0x18 + i] = 0;
    }
  }

  // Transforms from a full size VPB to an NTSC-IPL 0x80-sized VPB.
  void Compress()
  {
    u16* words = (u16*)this;
    for (int i = 0; i < 0x18; ++i)
    {
      words[0x18 + i] = words[0x30 + i];
      words[0x30 + i] = 0;
    }
    for (int i = 0; i < 0x10; ++i)
    {
      words[0x30 + i] = words[0x58 + i];
      words[0x58 + i] = 0;
    }
    for (int i = 0; i < 0x40; ++i)
    {
      words[0x40 + i] = words[0x80 + i];
      words[0x80 + i] = 0;
    }
  }
};

struct ReverbPB
{
  // If zero, skip this reverb PB.
  u16 enabled;
  // Size of the circular buffer in MRAM, expressed in number of 0x50 samples
  // blocks (0xA0 bytes).
  u16 circular_buffer_size;
  // Base address of the circular buffer in MRAM.
  u16 circular_buffer_base_h;
  u16 circular_buffer_base_l;
  DEFINE_32BIT_ACCESSOR(circular_buffer_base, CircularBufferBase)

  struct Destination
  {
    u16 buffer_id;  // See VPB::Channel::id.
    u16 volume;     // 1.15 format.
  };
  Destination dest[2];

  // Coefficients for an 8-tap filter applied to each reverb buffer before
  // adding its data to the destination.
  s16 filter_coeffs[8];
};
#pragma pack(pop)

ZeldaAudioRenderer::ZeldaAudioRenderer(Core::System& system) : m_system(system)
{
}

ZeldaAudioRenderer::~ZeldaAudioRenderer() = default;

void ZeldaAudioRenderer::PrepareFrame()
{
  if (m_prepared)
    return;

  m_buf_front_left.fill(0);
  m_buf_front_right.fill(0);

  ApplyVolumeInPlace_1_15(&m_buf_back_left, 0x6784);
  ApplyVolumeInPlace_1_15(&m_buf_back_right, 0x6784);

// TODO: Back left and back right should have a filter applied to them,
// then get mixed into front left and front right. In practice, TWW never
// uses this AFAICT. PanicAlert to help me find places that use this.
#ifdef STRICT_ZELDA_HLE
  if (!(m_flags & LIGHT_PROTOCOL) && (m_buf_back_left[0] != 0 || m_buf_back_right[0] != 0))
    PanicAlertFmt("Zelda HLE using back mixing buffers");
#endif

  // Add reverb data from previous frame.
  ApplyReverb(false);
  AddBuffersWithVolume(m_buf_front_left_reverb.data(), m_buf_back_left_reverb.data(), 0x50, 0x7FFF);
  AddBuffersWithVolume(m_buf_front_right_reverb.data(), m_buf_back_left_reverb.data(), 0x50,
                       0xB820);
  AddBuffersWithVolume(m_buf_front_left_reverb.data(), m_buf_back_right_reverb.data() + 0x28, 0x28,
                       0xB820);
  AddBuffersWithVolume(m_buf_front_right_reverb.data(), m_buf_back_right_reverb.data() + 0x28, 0x28,
                       0x7FFF);
  m_buf_back_left_reverb.fill(0);
  m_buf_back_right_reverb.fill(0);

  // Prepare patterns 2/3 - they are not constant unlike 0/1.
  s16* pattern2 = m_const_patterns.data() + 2 * 0x40;
  s32 yn2 = pattern2[0x40 - 2], yn1 = pattern2[0x40 - 1], v;
  for (int i = 0; i < 0x40; i += 2)
  {
    v = yn2 * yn1 - (pattern2[i] << 16);
    yn2 = yn1;
    yn1 = pattern2[i];
    pattern2[i] = v >> 16;

    v = 2 * (yn2 * yn1 + (pattern2[i + 1] << 16));
    yn2 = yn1;
    yn1 = pattern2[i + 1];
    pattern2[i + 1] = v >> 16;
  }
  s16* pattern3 = m_const_patterns.data() + 3 * 0x40;
  yn2 = pattern3[0x40 - 2];
  yn1 = pattern3[0x40 - 1];
  s16 acc = yn1;
  s16 step = pattern3[0] + ((yn1 * yn2 + ((yn2 << 16) + yn1)) >> 16);
  step = (step & 0x1FF) | 0x2000;
  for (s32 i = 0; i < 0x40; ++i)
    pattern3[i] = acc + (i + 1) * step;

  m_prepared = true;
}

void ZeldaAudioRenderer::ApplyReverb(bool post_rendering)
{
  if (!m_reverb_pb_base_addr)
  {
#ifdef STRICT_ZELDA_HLE
    PanicAlertFmt("Trying to apply reverb without available parameters.");
#endif
    return;
  }

  // Each of the 4 RPBs maps to one of these buffers.
  MixingBuffer* reverb_buffers[4] = {
      &m_buf_unk0_reverb,
      &m_buf_unk1_reverb,
      &m_buf_front_left_reverb,
      &m_buf_front_right_reverb,
  };
  std::array<s16, 8>* last8_samples_buffers[4] = {
      &m_buf_unk0_reverb_last8,
      &m_buf_unk1_reverb_last8,
      &m_buf_front_left_reverb_last8,
      &m_buf_front_right_reverb_last8,
  };

  auto& memory = m_system.GetMemory();
  for (u16 rpb_idx = 0; rpb_idx < 4; ++rpb_idx)
  {
    ReverbPB rpb{};
    u32 rpb_addr = m_reverb_pb_base_addr + rpb_idx * sizeof(ReverbPB);
    memory.CopyFromEmuSwapped(reinterpret_cast<u16*>(&rpb), rpb_addr, sizeof(ReverbPB));

    if (!rpb.enabled)
      continue;

    u16 mram_buffer_idx = m_reverb_pb_frames_count[rpb_idx];

    u32 mram_addr = rpb.GetCircularBufferBase() + mram_buffer_idx * 0x50 * sizeof(s16);

    if (!post_rendering)
    {
      // 8 more samples because of the filter order. The first 8 samples
      // are the last 8 samples of the previous frame.
      std::array<s16, 0x58> buffer;
      for (u16 i = 0; i < 8; ++i)
        buffer[i] = (*last8_samples_buffers[rpb_idx])[i];

      memory.CopyFromEmuSwapped(&buffer[8], mram_addr, 0x50 * sizeof(s16));

      for (u16 i = 0; i < 8; ++i)
        (*last8_samples_buffers[rpb_idx])[i] = buffer[0x50 + i];

      auto ApplyFilter = [&] {
        // Filter the buffer using provided coefficients.
        for (u16 i = 0; i < 0x50; ++i)
        {
          s32 sample = 0;
          for (u16 j = 0; j < 8; ++j)
            sample += (s32)buffer[i + j] * rpb.filter_coeffs[j];
          sample >>= 15;
          buffer[i] = std::clamp(sample, -0x8000, 0x7FFF);
        }
      };

      // LSB set -> pre-filtering.
      if (rpb.enabled & 1)
        ApplyFilter();

      for (const auto& dest : rpb.dest)
      {
        if (dest.buffer_id == 0)
          continue;

        MixingBuffer* dest_buffer = BufferForID(dest.buffer_id);
        if (!dest_buffer)
        {
#ifdef STRICT_ZELDA_HLE
          PanicAlertFmt("RPB mixing to an unknown buffer: {:04x}", dest.buffer_id);
#endif
          continue;
        }
        AddBuffersWithVolume(dest_buffer->data(), buffer.data(), 0x50, dest.volume);
      }

      // LSB not set, bit 1 set -> post-filtering.
      if (rpb.enabled & 2)
        ApplyFilter();

      for (u16 i = 0; i < 0x50; ++i)
        (*reverb_buffers[rpb_idx])[i] = buffer[i];
    }
    else
    {
      MixingBuffer* buffer = reverb_buffers[rpb_idx];

      // Upload the reverb data to RAM.
      memory.CopyToEmuSwapped(mram_addr, buffer->data(), sizeof(*buffer));

      mram_buffer_idx = (mram_buffer_idx + 1) % rpb.circular_buffer_size;
      m_reverb_pb_frames_count[rpb_idx] = mram_buffer_idx;
    }
  }
}

ZeldaAudioRenderer::MixingBuffer* ZeldaAudioRenderer::BufferForID(u16 buffer_id)
{
  switch (buffer_id)
  {
  case 0x0D00:
    return &m_buf_front_left;
  case 0x0D60:
    return &m_buf_front_right;
  case 0x0F40:
    return &m_buf_back_left;
  case 0x0CA0:
    return &m_buf_back_right;
  case 0x0E80:
    return &m_buf_front_left_reverb;
  case 0x0EE0:
    return &m_buf_front_right_reverb;
  case 0x0C00:
    return &m_buf_back_left_reverb;
  case 0x0C50:
    return &m_buf_back_right_reverb;
  case 0x0DC0:
    return &m_buf_unk0_reverb;
  case 0x0E20:
    return &m_buf_unk1_reverb;
  case 0x09A0:
    return &m_buf_unk0;  // Used by the GC IPL as a reverb dest.
  case 0x0FA0:
    return &m_buf_unk1;  // Used by the GC IPL as a mixing dest.
  case 0x0B00:
    return &m_buf_unk2;  // Used by Pikmin 1 as a mixing dest.
  default:
    return nullptr;
  }
}

void ZeldaAudioRenderer::ApplyLowPassFilter(MixingBuffer* buf, VPB* vpb)
{
  s32 yn1 = vpb->reset_vpb ? 0 : vpb->low_pass_yn1;
  s32 xn1 = vpb->reset_vpb ? 0 : vpb->low_pass_xn1;

  // 9.7 format I think.
  s32 coeff = vpb->low_pass_coeff;

  for (int i = 0; i < 0x50; ++i)
  {
    s32 xn0 = (*buf)[i];
    s64 tmp = xn0 - xn1;
    tmp *= coeff;
    tmp >>= 7;
    tmp += yn1;
    s16 yn0 = std::clamp<s64>(tmp, -0x8000, 0x7FFF);
    (*buf)[i] = yn0;

    yn1 = yn0;
    xn1 = xn0;
  }

  vpb->low_pass_yn1 = yn1;
  vpb->low_pass_xn1 = xn1;
}

void ZeldaAudioRenderer::ApplyBiquadFilter(MixingBuffer* buf, VPB* vpb)
{
  s32 xn1 = vpb->biquad_xn1;
  s32 xn2 = vpb->biquad_xn2;
  s32 yn1 = vpb->biquad_yn1;
  s32 yn2 = vpb->biquad_yn2;

  for (int i = 0; i < 0x50; ++i)
  {
    s32 xn0 = (*buf)[i];
    s64 tmp = 0;
    tmp += vpb->biquad_bn1 * xn1;
    tmp += vpb->biquad_bn2 * xn2;
    tmp += vpb->biquad_an1 * yn1;
    tmp += vpb->biquad_an2 * yn2;
    s16 yn0 = std::clamp<s64>(tmp >> 15, -0x8000, 0x7FFF);
    (*buf)[i] = yn0;

    xn2 = xn1;
    xn1 = xn0;
    yn2 = yn1;
    yn1 = yn0;
  }

  vpb->biquad_xn1 = xn1;
  vpb->biquad_xn2 = xn2;
  vpb->biquad_yn1 = yn1;
  vpb->biquad_yn2 = yn2;
}

extern "C" { unsigned g_zelda_frames, g_zelda_voices, g_zelda_peak, g_zelda_vol; }   /* diagnostics (GC2PC_AITRACE, runtime/hle/audio.c) */
void ZeldaAudioRenderer::AddVoice(u16 voice_id)
{
  g_zelda_voices++;
  VPB vpb;
  FetchVPB(voice_id, &vpb);

  if (!vpb.enabled || vpb.done)
    return;
  { static int t = -1; if (t < 0) t = getenv("GC2PC_VPBTRACE") != nullptr;   /* diagnostics: active voices, once per voice per ~second */
    static unsigned last[256];
    extern unsigned g_zelda_frames;
    if (t && voice_id < 256 && g_zelda_frames - last[voice_id] >= 400) { last[voice_id] = g_zelda_frames;
      fprintf(stderr, "[vpb] f%u v%u src %u base %08x loop %08x pos %04x%04x end_req %u dolby %u vol %d/%d\n", g_zelda_frames, voice_id, vpb.samples_source_type,
              vpb.GetBaseAddress(), vpb.GetLoopStartPosition(), vpb.current_position_h, 0, vpb.end_requested, vpb.use_dolby_volume, (int)vpb.dolby_volume_current, (int)vpb.dolby_volume_target); } }

  MixingBuffer input_samples;
  LoadInputSamples(&input_samples, &vpb);

  if (vpb.low_pass_coeff != 0)
  {
    ApplyLowPassFilter(&input_samples, &vpb);
  }

#ifdef STRICT_ZELDA_HLE
  if (vpb.variable_fir_filter_size != 0)
  {
    ERROR_LOG_FMT(DSPHLE, "TODO: variable FIR filter of size {}", vpb.variable_fir_filter_size);
  }
#endif

  if (vpb.enable_biquad_filter && (vpb.biquad_an2 != 0 || vpb.biquad_an1 != 0 ||
                                   vpb.biquad_bn2 != 0 || vpb.biquad_bn1 != 0x7FFF))
  {
    ApplyBiquadFilter(&input_samples, &vpb);
  }

  if (vpb.use_dolby_volume)
  {
    if (vpb.end_requested)
    {
      vpb.dolby_volume_target = vpb.dolby_volume_current / 2;
      if (vpb.dolby_volume_target == 0)
        vpb.done = true;
    }

    // Each of these volumes is in 1.15 fixed format.
    s16 right_volume = m_sine_table[vpb.GetDolbyVoiceX()];
    s16 back_volume = m_sine_table[vpb.GetDolbyVoiceY()];
    s16 left_volume = m_sine_table[vpb.GetDolbyVoiceX() ^ 0x7F];
    s16 front_volume = m_sine_table[vpb.GetDolbyVoiceY() ^ 0x7F];

    // Compute volume for each quadrant.
    u16 shift_factor = (m_flags & MAKE_DOLBY_LOUDER) ? 15 : 16;
    s16 quadrant_volumes[4] = {
        (s16)((left_volume * front_volume) >> shift_factor),
        (s16)((left_volume * back_volume) >> shift_factor),
        (s16)((right_volume * front_volume) >> shift_factor),
        (s16)((right_volume * back_volume) >> shift_factor),
    };

    // Compute the volume delta for each sample to match the difference
    // between current and target volume.
    s16 delta = vpb.dolby_volume_target - vpb.dolby_volume_current;
    s16 volume_deltas[4];
    for (size_t i = 0; i < 4; ++i)
      volume_deltas[i] = ((u16)quadrant_volumes[i] * delta) >> shift_factor;

    // Apply master volume to each quadrant.
    for (s16& quadrant_volume : quadrant_volumes)
      quadrant_volume = (quadrant_volume * vpb.dolby_volume_current) >> shift_factor;

    // Compute reverb volume and ramp deltas.
    s16 reverb_volumes[4], reverb_volume_deltas[4];
    for (size_t i = 0; i < 4; ++i)
    {
      reverb_volumes[i] = (quadrant_volumes[i] * vpb.dolby_reverb_factor) >> shift_factor;
      reverb_volume_deltas[i] = (volume_deltas[i] * vpb.dolby_reverb_factor) >> shift_factor;
    }

    struct
    {
      MixingBuffer* buffer;
      s16 volume;
      s16 volume_delta;
    } buffers[8] = {
        {&m_buf_front_left, quadrant_volumes[0], volume_deltas[0]},
        {&m_buf_back_left, quadrant_volumes[1], volume_deltas[1]},
        {&m_buf_front_right, quadrant_volumes[2], volume_deltas[2]},
        {&m_buf_back_right, quadrant_volumes[3], volume_deltas[3]},

        {&m_buf_front_left_reverb, reverb_volumes[0], reverb_volume_deltas[0]},
        {&m_buf_back_left_reverb, reverb_volumes[1], reverb_volume_deltas[1]},
        {&m_buf_front_right_reverb, reverb_volumes[2], reverb_volume_deltas[2]},
        {&m_buf_back_right_reverb, reverb_volumes[3], reverb_volume_deltas[3]},
    };
    for (const auto& buffer : buffers)
    {
      AddBuffersWithVolumeRamp(buffer.buffer, input_samples, buffer.volume << 16,
                               (buffer.volume_delta << 16) / (s32)buffer.buffer->size());
    }

    vpb.dolby_volume_current = vpb.dolby_volume_target;
  }
  else
  {
    // TODO: Store input samples if requested by the VPB.

    int num_channels = (m_flags & FOUR_MIXING_DESTS) ? 4 : 6;
    if (vpb.end_requested)
    {
      bool all_mute = true;
      for (int i = 0; i < num_channels; ++i)
      {
        vpb.channels[i].target_volume = vpb.channels[i].current_volume / 2;
        all_mute &= (vpb.channels[i].target_volume == 0);
      }
      if (all_mute)
        vpb.done = true;
    }

    for (int i = 0; i < num_channels; ++i)
    {
      if (!vpb.channels[i].id)
        continue;

      // Some UCode versions provide the delta directly instead of
      // providing a target volume.
      s16 volume_delta;
      if (m_flags & VOLUME_EXPLICIT_STEP)
        volume_delta = vpb.channels[i].target_volume;
      else
        volume_delta = vpb.channels[i].target_volume - vpb.channels[i].current_volume;

      s32 volume_step = (volume_delta << 16) / (s32)input_samples.size();  // In 1.31 format.

      // TODO: The last value of each channel structure is used to
      // determine whether a channel should be skipped or not. Not
      // implemented yet.

      if (!vpb.channels[i].current_volume && !volume_step)
        continue;

      MixingBuffer* dst_buffer = BufferForID(vpb.channels[i].id);
      if (!dst_buffer)
      {
#ifdef STRICT_ZELDA_HLE
        PanicAlertFmt("Mixing to an unmapped buffer: {:04x}", vpb.channels[i].id);
#endif
        continue;
      }

      s32 new_volume = AddBuffersWithVolumeRamp(dst_buffer, input_samples,
                                                vpb.channels[i].current_volume << 16, volume_step);
      vpb.channels[i].current_volume = new_volume >> 16;
    }
  }

  // By then the VPB has been reset, unless we're in the "constant sample" /
  // silence mode.
  if (!vpb.use_constant_sample)
    vpb.reset_vpb = false;

  StoreVPB(voice_id, &vpb);
}

void ZeldaAudioRenderer::FinalizeFrame()
{
  g_zelda_frames++;
  // TODO: Dolby mixing.

  ApplyVolumeInPlace_4_12(&m_buf_front_left, m_output_volume);
  ApplyVolumeInPlace_4_12(&m_buf_front_right, m_output_volume);
  for (s16 v : m_buf_front_left) { unsigned a = v < 0 ? -(int)v : v; if (a > g_zelda_peak) g_zelda_peak = a; }
  g_zelda_vol = m_output_volume;

  auto& memory = m_system.GetMemory();
  memory.CopyToEmuSwapped(m_output_lbuf_addr, m_buf_front_left.data(), sizeof(m_buf_front_left));
  memory.CopyToEmuSwapped(m_output_rbuf_addr, m_buf_front_right.data(), sizeof(m_buf_front_right));
  m_output_lbuf_addr += sizeof(m_buf_front_left);
  m_output_rbuf_addr += sizeof(m_buf_front_right);

  // TODO: Some more Dolby mixing.

  ApplyReverb(true);

  m_prepared = false;
}

void ZeldaAudioRenderer::FetchVPB(u16 voice_id, VPB* vpb)
{
  auto& memory = m_system.GetMemory();
  u16* vpb_words = (u16*)vpb;

  // A few versions of the UCode have VPB of size 0x80 (vs. the standard
  // 0xC0). The whole 0x40-0x80 part is gone. Handle that by moving things
  // around.
  u32 vpb_size = ((m_flags & TINY_VPB) ? 0x80 : 0xC0) * sizeof(u16);

  u32 base_idx = voice_id * vpb_size;
  memory.CopyFromEmuSwapped(vpb_words, m_vpb_base_addr + base_idx, vpb_size);

  if (m_flags & TINY_VPB)
    vpb->Uncompress();
}

void ZeldaAudioRenderer::StoreVPB(u16 voice_id, VPB* vpb)
{
  auto& memory = m_system.GetMemory();
  u16* vpb_words = (u16*)vpb;

  u32 vpb_size = ((m_flags & TINY_VPB) ? 0x80 : 0xC0) * sizeof(u16);
  u32 base_idx = voice_id * vpb_size;

  if (m_flags & TINY_VPB)
    vpb->Compress();

  // Only the first 0x80 words are transferred back - the rest is read-only.
  memory.CopyToEmuSwapped(m_vpb_base_addr + base_idx, vpb_words, vpb_size - 0x80);
}

void ZeldaAudioRenderer::LoadInputSamples(MixingBuffer* buffer, VPB* vpb)
{
  // Input data pre-resampling. Resampled into the mixing buffer parameter at
  // the end of processing, if needed.
  //
  // Maximum of 0x500 samples here - see NeededRawSamplesCount to understand
  // this practical limit (resampling_ratio = 0xFFFF -> 0x500 samples).
  //
  // If current_pos_frac contains an (invalid) non-fractional part, it can push
  // this up by another 15 samples. Which DownloadAFCSamplesFromARAM then rounds
  // up to the next multiple of 16. So add an extra 0x10 samples to be safe.
  //
  // Plus we need an extra four samples at the start to hold the last four
  // samples from the previous frame.

  std::array<s16, 4 + 0x500 + 0x10> raw_input_samples;
  for (size_t i = 0; i < 4; ++i)
    raw_input_samples[i] = vpb->resample_buffer[i];

  if (vpb->use_constant_sample)
  {
    buffer->fill(vpb->constant_sample);
    return;
  }

  switch (vpb->samples_source_type)
  {
  case VPB::SRC_SQUARE_WAVE:
  case VPB::SRC_SQUARE_WAVE_25PCT:
  {
    u32 shift;
    if (vpb->samples_source_type == VPB::SRC_SQUARE_WAVE)
      shift = 1;
    else
      shift = 2;
    u32 mask = (1 << shift) - 1;
    u32 ratio = vpb->resampling_ratio << (shift - 1);

    u32 pos = vpb->current_pos_frac << shift;
    for (s16& sample : *buffer)
    {
      sample = ((pos >> 16) & mask) ? 0xC000 : 0x4000;
      pos += ratio;
    }
    vpb->current_pos_frac = (pos >> shift) & 0xFFFF;
    break;
  }

  case VPB::SRC_SAW_WAVE:
  {
    u32 pos = vpb->current_pos_frac;
    for (s16& sample : *buffer)
    {
      sample = pos & 0xFFFF;
      pos += (vpb->resampling_ratio) >> 1;
    }
    vpb->current_pos_frac = pos & 0xFFFF;
    break;
  }

  case VPB::SRC_CONST_PATTERN_0:
  case VPB::SRC_CONST_PATTERN_0_VARIABLE_STEP:
  case VPB::SRC_CONST_PATTERN_1:
  case VPB::SRC_CONST_PATTERN_2:
  case VPB::SRC_CONST_PATTERN_3:
  {
    const u16 PATTERN_SIZE = 0x40;

    struct PatternInfo
    {
      u16 idx;
      bool variable_step;
    };
    std::map<u16, PatternInfo> samples_source_to_pattern = {
        {VPB::SRC_CONST_PATTERN_0, {0, false}}, {VPB::SRC_CONST_PATTERN_0_VARIABLE_STEP, {0, true}},
        {VPB::SRC_CONST_PATTERN_1, {1, false}}, {VPB::SRC_CONST_PATTERN_2, {2, false}},
        {VPB::SRC_CONST_PATTERN_3, {3, false}},
    };
    auto& pattern_info = samples_source_to_pattern[vpb->samples_source_type];
    u16 pattern_offset = pattern_info.idx * PATTERN_SIZE;
    s16* pattern = m_const_patterns.data() + pattern_offset;

    u32 pos = vpb->current_pos_frac << 6;   // log2(PATTERN_SIZE)
    u32 step = vpb->resampling_ratio << 5;  // FIXME: ucode 24B22038 shifts by 6 (?)

    for (size_t i = 0; i < buffer->size(); ++i)
    {
      (*buffer)[i] = pattern[pos >> 16];
      pos = (pos + step) % (PATTERN_SIZE << 16);
      if (pattern_info.variable_step)
        pos = ((pos << 10) + m_buf_back_right[i] * vpb->resampling_ratio) >> 10;
    }

    vpb->current_pos_frac = pos >> 6;
    break;
  }

  case VPB::SRC_PCM8_FROM_ARAM:
    DownloadPCMSamplesFromARAM<s8>(raw_input_samples.data() + 4, vpb, NeededRawSamplesCount(*vpb));
    Resample(vpb, raw_input_samples.data(), buffer);
    break;

  case VPB::SRC_AFC_HQ_FROM_ARAM:
  case VPB::SRC_AFC_LQ_FROM_ARAM:
    DownloadAFCSamplesFromARAM(raw_input_samples.data() + 4, vpb, NeededRawSamplesCount(*vpb));
    Resample(vpb, raw_input_samples.data(), buffer);
    break;

  case VPB::SRC_PCM16_FROM_ARAM:
    DownloadPCMSamplesFromARAM<s16>(raw_input_samples.data() + 4, vpb, NeededRawSamplesCount(*vpb));
    Resample(vpb, raw_input_samples.data(), buffer);
    break;

  case VPB::SRC_PCM16_FROM_MRAM:
    DownloadRawSamplesFromMRAM(raw_input_samples.data() + 4, vpb, NeededRawSamplesCount(*vpb));
    Resample(vpb, raw_input_samples.data(), buffer);
    break;

  default:
    PanicAlertFmt("Using an unknown/unimplemented sample source: {:04x}", vpb->samples_source_type);
    buffer->fill(0);
    return;
  }
}

u16 ZeldaAudioRenderer::NeededRawSamplesCount(const VPB& vpb)
{
  // Both of these are 4.12 fixed point, so shift by 12 to get the int part.
  return (vpb.current_pos_frac + 0x50 * vpb.resampling_ratio) >> 12;
}

void ZeldaAudioRenderer::Resample(VPB* vpb, const s16* src, MixingBuffer* dst)
{
  // Both in 20.12 format.
  u32 ratio = vpb->resampling_ratio;
  u32 pos = vpb->current_pos_frac;

  // Check if we need to do some interpolation. If the resampling ratio is
  // more than 4:1, it's not worth it.
  if ((ratio >> 12) >= 4)
  {
    for (s16& dst_sample : *dst)
    {
      pos += ratio;
      dst_sample = src[pos >> 12];
    }
  }
  else
  {
    for (auto& dst_sample : *dst)
    {
      // We have 0x40 * 4 coeffs that need to be selected based on the
      // most significant bits of the fractional part of the position. 12
      // bits >> 6 = 6 bits = 0x40. Multiply by 4 since there are 4
      // consecutive coeffs.
      u32 coeffs_idx = ((pos & 0xFFF) >> 6) * 4;
      const s16* coeffs = &m_resampling_coeffs[coeffs_idx];
      const s16* input = &src[pos >> 12];

      s64 dst_sample_unclamped = 0;
      for (size_t i = 0; i < 4; ++i)
        dst_sample_unclamped += (s64)2 * coeffs[i] * input[i];
      dst_sample_unclamped >>= 16;

      dst_sample = (s16)std::clamp<s64>(dst_sample_unclamped, -0x8000, 0x7FFF);

      pos += ratio;
    }
  }

  for (u32 i = 0; i < 4; ++i)
    vpb->resample_buffer[i] = src[(pos >> 12) + i];
  vpb->constant_sample = (*dst)[dst->size() - 1];
  vpb->current_pos_frac = pos & 0xFFF;
}

static u8* GetARAMPointerForRange(const Core::System& system, u32 aram_base_addr, u32 offset,
                                  size_t size)
{
  if (system.IsWii())
  {
    const auto& memory = system.GetMemory();
    return memory.GetPointerForRange(aram_base_addr + offset, size);
  }
  else
  {
    const auto& dsp = system.GetDSP();
    if (offset >= dsp.GetARAMSize() || size > dsp.GetARAMSize() - offset)
      return nullptr;
    return system.GetDSP().GetARAMPtr() + offset;
  }
}

template <typename T>
void ZeldaAudioRenderer::DownloadPCMSamplesFromARAM(s16* dst, VPB* vpb, u16 requested_samples_count)
{
  if (vpb->done)
  {
    for (u16 i = 0; i < requested_samples_count; ++i)
      dst[i] = 0;
    return;
  }

  if (vpb->reset_vpb)
  {
    vpb->SetRemainingLength(vpb->GetLoopStartPosition() - vpb->GetCurrentPosition());
    vpb->SetCurrentARAMAddr(vpb->GetBaseAddress() + vpb->GetCurrentPosition() * sizeof(T));
  }

  vpb->end_reached = false;
  while (requested_samples_count)
  {
    if (vpb->end_reached)
    {
      vpb->end_reached = false;
      if (!vpb->is_looping)
      {
        for (u16 i = 0; i < requested_samples_count; ++i)
          dst[i] = 0;
        vpb->done = true;
        break;
      }
      vpb->SetCurrentPosition(vpb->GetLoopAddress());
      vpb->SetRemainingLength(vpb->GetLoopStartPosition() - vpb->GetCurrentPosition());
      vpb->SetCurrentARAMAddr(vpb->GetBaseAddress() + vpb->GetCurrentPosition() * sizeof(T));
    }

    u16 samples_to_download = std::min(vpb->GetRemainingLength(), (u32)requested_samples_count);
    T* src_ptr = reinterpret_cast<T*>(GetARAMPointerForRange(
        m_system, m_aram_base_addr, vpb->GetCurrentARAMAddr(), samples_to_download * sizeof(T)));

    for (u16 i = 0; i < samples_to_download; ++i)
      *dst++ = Common::FromBigEndian<T>(*src_ptr++) << (16 - 8 * sizeof(T));

    vpb->SetRemainingLength(vpb->GetRemainingLength() - samples_to_download);
    vpb->SetCurrentARAMAddr(vpb->GetCurrentARAMAddr() + samples_to_download * sizeof(T));
    requested_samples_count -= samples_to_download;
    if (!vpb->GetRemainingLength())
      vpb->end_reached = true;
  }
}

void ZeldaAudioRenderer::DownloadAFCSamplesFromARAM(s16* dst, VPB* vpb, u16 requested_samples_count)
{
  if (vpb->reset_vpb)
  {
    *vpb->AFCYN1() = 0;
    *vpb->AFCYN2() = 0;
    vpb->afc_remaining_decoded_samples = 0;
    vpb->SetRemainingLength(vpb->GetLoopStartPosition());
    vpb->SetCurrentARAMAddr(vpb->GetBaseAddress());
  }

  if (vpb->done)
  {
    for (u16 i = 0; i < requested_samples_count; ++i)
      dst[i] = 0;
    return;
  }

  if (vpb->afc_remaining_decoded_samples > 0x10) [[unlikely]]
  {
    ERROR_LOG_FMT(DSPHLE, "afc_remaining_decoded_samples > 0x10");
    vpb->afc_remaining_decoded_samples = 0x10;
  }

  // Try several things until we have output enough samples.
  while (true)
  {
    // Try to push currently cached/already decoded samples.
    u16 remaining_to_output = std::min(vpb->afc_remaining_decoded_samples, requested_samples_count);
    s16* base = &vpb->afc_remaining_samples[0x10 - vpb->afc_remaining_decoded_samples];
    for (size_t i = 0; i < remaining_to_output; ++i)
      *dst++ = base[i];

    vpb->afc_remaining_decoded_samples -= remaining_to_output;
    requested_samples_count -= remaining_to_output;

    if (requested_samples_count == 0)
    {
      return;  // We have output everything we needed.
    }
    else if (requested_samples_count <= vpb->GetRemainingLength())
    {
      // Each AFC block is 16 samples.
      u16 requested_blocks_count = (requested_samples_count + 0xF) >> 4;
      u16 decoded_samples_count = requested_blocks_count << 4;

      if (decoded_samples_count < vpb->GetRemainingLength())
      {
        vpb->afc_remaining_decoded_samples = decoded_samples_count - requested_samples_count;
        vpb->SetRemainingLength(vpb->GetRemainingLength() - decoded_samples_count);
      }
      else
      {
        vpb->afc_remaining_decoded_samples = vpb->GetRemainingLength() - requested_samples_count;
        vpb->SetRemainingLength(0);
      }

      DecodeAFC(vpb, dst, requested_blocks_count);

      if (vpb->afc_remaining_decoded_samples)
      {
        for (size_t i = 0; i < 0x10; ++i)
          vpb->afc_remaining_samples[i] = dst[decoded_samples_count - 0x10 + i];

        if (!vpb->GetRemainingLength() && vpb->GetLoopStartPosition())
        {
          // Adjust remaining samples to account for the future loop iteration.
          base = vpb->afc_remaining_samples + ((vpb->GetLoopStartPosition() + 0xF) & 0xF);
          for (size_t i = 0; i < vpb->afc_remaining_decoded_samples; ++i)
            vpb->afc_remaining_samples[0x10 - i - 1] = *base--;
        }
      }

      return;
    }
    else
    {
      // More samples asked than available. Either complete the sound, or
      // start looping.
      if (vpb->GetRemainingLength())  // Skip if we cannot load anything.
      {
        requested_samples_count -= vpb->GetRemainingLength();
        u16 requested_blocks_count = (vpb->GetRemainingLength() + 0xF) >> 4;
        DecodeAFC(vpb, dst, requested_blocks_count);
        dst += vpb->GetRemainingLength();
      }

      if (!vpb->is_looping)
      {
        vpb->done = true;
        for (size_t i = 0; i < requested_samples_count; ++i)
          *dst++ = 0;
        return;
      }
      else
      {
        // We need to loop. Compute the new position, decode a block,
        // and loop back to the beginning of the download logic.

        // Use the fact that the sample source number also represents
        // the number of bytes per 16 samples.
        u32 loop_off_in_bytes = (vpb->GetLoopAddress() >> 4) * vpb->samples_source_type;
        u32 loop_start_addr = vpb->GetBaseAddress() + loop_off_in_bytes;
        vpb->SetCurrentARAMAddr(loop_start_addr);

        *vpb->AFCYN2() = vpb->loop_yn2;
        *vpb->AFCYN1() = vpb->loop_yn1;

        DecodeAFC(vpb, vpb->afc_remaining_samples, 1);

        // Realign and recompute the number of internally cached
        // samples and the current position.
        vpb->afc_remaining_decoded_samples = 0x10 - (vpb->GetLoopAddress() & 0xF);

        u32 remaining_length = vpb->GetLoopStartPosition();
        remaining_length -= vpb->afc_remaining_decoded_samples;
        remaining_length -= vpb->GetLoopAddress();
        vpb->SetRemainingLength(remaining_length);
        continue;
      }
    }
  }
}

void ZeldaAudioRenderer::DecodeAFC(VPB* vpb, s16* dst, size_t block_count)
{
  u32 addr = vpb->GetCurrentARAMAddr();
  u8* src = (u8*)GetARAMPointerForRange(m_system, m_aram_base_addr, addr,
                                        block_count * vpb->samples_source_type);
  vpb->SetCurrentARAMAddr(addr + (u32)block_count * vpb->samples_source_type);

  for (size_t b = 0; b < block_count; ++b)
  {
    s16 nibbles[16];
    s16 delta = 1 << ((*src >> 4) & 0xF);
    s16 idx = (*src & 0xF);
    src++;

    if (vpb->samples_source_type == VPB::SRC_AFC_HQ_FROM_ARAM)
    {
      // 4-bit samples
      for (size_t i = 0; i < 16; i += 2)
      {
        nibbles[i + 0] = *src >> 4;
        nibbles[i + 1] = *src & 0xF;
        src++;
      }
      for (auto& nibble : nibbles)
        nibble = s16(nibble << 12) >> 1;
    }
    else
    {
      // 2-bit samples
      for (size_t i = 0; i < 16; i += 4)
      {
        nibbles[i + 0] = (*src >> 6) & 3;
        nibbles[i + 1] = (*src >> 4) & 3;
        nibbles[i + 2] = (*src >> 2) & 3;
        nibbles[i + 3] = (*src >> 0) & 3;
        src++;
      }
      for (auto& nibble : nibbles)
        nibble = s16(nibble << 14) >> 1;
    }

    s32 yn1 = *vpb->AFCYN1(), yn2 = *vpb->AFCYN2();
    for (s16 nibble : nibbles)
    {
      s32 sample = delta * nibble + yn1 * m_afc_coeffs[idx * 2] + yn2 * m_afc_coeffs[idx * 2 + 1];
      sample >>= 11;
      sample = std::clamp(sample, -0x8000, 0x7fff);
      *dst++ = (s16)sample;
      yn2 = yn1;
      yn1 = sample;
    }

    *vpb->AFCYN2() = yn2;
    *vpb->AFCYN1() = yn1;
  }
}

void ZeldaAudioRenderer::DownloadRawSamplesFromMRAM(s16* dst, VPB* vpb, u16 requested_samples_count)
{
  auto& memory = m_system.GetMemory();
  u32 addr = vpb->GetBaseAddress() + vpb->current_position_h * sizeof(u16);

  u32 remaining_length = vpb->GetRemainingLength();
  if (requested_samples_count > remaining_length)
  {
    s16 last_sample = 0;
    if (remaining_length != 0)
    {
      memory.CopyFromEmuSwapped(dst, addr, remaining_length * sizeof(s16));
      last_sample = dst[remaining_length - 1];
    }
    for (u16 i = remaining_length; i < requested_samples_count; ++i)
      *dst++ = last_sample;

    vpb->current_position_h += remaining_length;
    vpb->SetRemainingLength(0);
    vpb->done = true;
  }
  else
  {
    vpb->SetRemainingLength(remaining_length - requested_samples_count);
    vpb->samples_before_loop = vpb->loop_start_position_h - vpb->current_position_h;
    if (requested_samples_count <= vpb->samples_before_loop)
    {
      memory.CopyFromEmuSwapped(dst, addr, requested_samples_count * sizeof(s16));
      vpb->current_position_h += requested_samples_count;
    }
    else
    {
      memory.CopyFromEmuSwapped(dst, addr, vpb->samples_before_loop * sizeof(s16));
      vpb->SetBaseAddress(vpb->GetLoopAddress());
      vpb->current_position_h = requested_samples_count - vpb->samples_before_loop;
      memory.CopyFromEmuSwapped(dst + vpb->samples_before_loop, vpb->GetLoopAddress(),
                                vpb->current_position_h * sizeof(s16));
    }
  }
}

void ZeldaAudioRenderer::DoState(PointerWrap& p)
{
  p.Do(m_flags);
  p.Do(m_prepared);

  p.Do(m_output_lbuf_addr);
  p.Do(m_output_rbuf_addr);
  p.Do(m_output_volume);

  p.Do(m_buf_front_left);
  p.Do(m_buf_front_right);
  p.Do(m_buf_back_left);
  p.Do(m_buf_back_right);
  p.Do(m_buf_front_left_reverb);
  p.Do(m_buf_front_right_reverb);
  p.Do(m_buf_back_left_reverb);
  p.Do(m_buf_back_right_reverb);
  p.Do(m_buf_unk0_reverb);
  p.Do(m_buf_unk1_reverb);
  p.Do(m_buf_unk0);
  p.Do(m_buf_unk1);
  p.Do(m_buf_unk2);

  p.Do(m_resampling_coeffs);
  p.Do(m_const_patterns);
  p.Do(m_sine_table);
  p.Do(m_afc_coeffs);

  p.Do(m_aram_base_addr);
  p.Do(m_vpb_base_addr);
  p.Do(m_reverb_pb_base_addr);

  p.Do(m_reverb_pb_frames_count);
  p.Do(m_buf_unk0_reverb_last8);
  p.Do(m_buf_unk1_reverb_last8);
  p.Do(m_buf_front_left_reverb_last8);
  p.Do(m_buf_front_right_reverb_last8);
}
}  // namespace DSP::HLE

// ------------------------------------------------------------------------------------------- gc2pc glue
namespace DSP::HLE {
static const u32 kZeldaCRCs[] = {0x86840740, 0x6ca33a6d, 0xd643001f, 0x6ba3b3ea, 0x24b22038, 0x2fcdf1ec, 0xdf059f68,
                                 0x4be6a5cb, 0x267fd05a, 0x42f64ac4, 0x56d36052, 0x6c3f6f94, 0xb7eb9a9c, 0xeaeb38cc};
void DSPHLE::SetUCode(u32 crc) {
  std::unique_ptr<UCodeInterface> next;
  if (crc == UCODE_ROM) next = std::make_unique<ROMUCode>(this, crc);
  else if (std::find(std::begin(kZeldaCRCs), std::end(kZeldaCRCs), crc) != std::end(kZeldaCRCs)) next = std::make_unique<ZeldaUCode>(this, crc);
  fprintf(stderr, "[dsp] microcode %08x booted: %s\n", crc, crc == UCODE_ROM ? "ROM" : next ? "Zelda/JAudio DAC (high-level audio)" : "unknown (mails acknowledged, no audio)");
  m_crc = crc; m_known = next != nullptr;
  m_mail.ClearPending();
  m_retired = std::move(m_ucode);   // may be the caller (HandleMail -> SetUCode): freed on the next mail
  m_ucode = std::move(next);
  if (m_ucode) m_ucode->Initialize();
}
}  // namespace DSP::HLE

static DSP::HLE::DSPHLE* g_dsphle;
extern "C" {
void dsp_hle_boot(void) {   // the DSP comes out of reset into its ROM, which waits for a microcode
  if (!g_dsphle) g_dsphle = new DSP::HLE::DSPHLE();
  g_dsphle->SetUCode(UCODE_ROM);
}
int dsp_hle_known(void) { return g_dsphle && g_dsphle->m_known; }
u32 dsp_hle_crc(void) { return g_dsphle ? g_dsphle->m_crc : 0xffffffffu; }
static int dsp_trace() { static int t = -1; if (t < 0) t = getenv("GC2PC_DSPTRACE") != nullptr; return t; }
void dsp_hle_mail(u32 mail) {
  if (!g_dsphle) dsp_hle_boot();
  { static int n; if (dsp_trace() && n++ < 400) fprintf(stderr, "[dsp] cpu->dsp %08x\n", mail); }
  g_dsphle->m_retired.reset();
  if (g_dsphle->m_ucode) g_dsphle->m_ucode->HandleMail(mail);
}
int dsp_hle_has_mail(void) { return g_dsphle && g_dsphle->m_mail.HasPending(); }
u32 dsp_hle_read_mail(void) {
  u32 m = g_dsphle ? g_dsphle->m_mail.Read() : 0;
  { static int n; if (dsp_trace() && n++ < 400) fprintf(stderr, "[dsp] dsp->cpu %08x\n", m); }
  return m;
}
void dsp_hle_push_mail(u32 mail, int irq) { if (g_dsphle) g_dsphle->m_mail.PushMail(mail, irq != 0); }
void dsp_hle_update(void) { if (g_dsphle && g_dsphle->m_ucode) { g_dsphle->m_retired.reset(); g_dsphle->m_ucode->Update(); } }
}
