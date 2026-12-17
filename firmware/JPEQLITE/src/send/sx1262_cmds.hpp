#pragma once
// sx1262_cmds.hpp -- SX1262 command encoding for the Wio-SX1262 on the
// spare XIAO ESP32S3 (portable; the SPI/GPIO glue is in the sketch).
//
// Why a hand-rolled driver instead of RadioLib: the receiver sketch
// proves RadioLib 7.x on this hardware, but (1) no RadioLib is
// installed in the arduino-cli toolchain here and downloading one
// was not part of the order, (2) EEW latency T4 is "SetTx issued",
// which needs direct control of that one SPI command (RadioLib's
// transmit() blocks for the whole airtime), and (3) the sketch then
// has no library-version dependency on YNGMT's PC (RadioLib 8 broke
// the SX1262 begin() signature the receiver uses).  Radio parameters
// are the proven ones; command bytes follow the SX1261/2 datasheet
// (Rev. 1.2, ch. 11/13).
//
// Parameters: JP LiteFast 923.0 MHz (YNGMT 2026-12-17; LongFast
// keeps the old Python JPEQ), SF9, BW 125 kHz, CR 4/5, sync word
// 0x2B, preamble 16, CRC on, LDRO off, TX power 10 dBm (within
// Wio-SX1262 certification), TCXO 1.8 V on DIO3, DIO2 as RF switch,
// current limit 140 mA, antenna switch GPIO38 HIGH=RX / LOW=TX.
// Pins: SCK=GPIO7 MISO=GPIO8 MOSI=GPIO9 NSS=GPIO41 DIO1=GPIO39
// RESET=GPIO42 BUSY=GPIO40 ANT_SW=GPIO38.

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace jpeq_send {

struct Sx1262Params {
  uint32_t freq_hz = 923000000;  // JP LiteFast
  uint8_t sf = 9;
  uint32_t bw_hz = 125000;
  uint8_t cr = 1;            // 1 = 4/5
  uint8_t sync_word = 0x2B;  // Meshtastic
  uint16_t preamble = 16;
  int8_t power_dbm = 10;  // Wio-SX1262 cert
  uint8_t tcxo_voltage_code = 0x02;  // 1.8 V
};

using CmdBuf = std::array<uint8_t, 16>;

// SetStandby: 0x00 = STDBY_RC, 0x01 = STDBY_XOSC.
inline size_t cmd_set_standby(CmdBuf& b, bool xosc) {
  b = {0x80, static_cast<uint8_t>(xosc ? 0x01 : 0x00)};
  return 2;
}
// SetPacketType: 0x01 = LoRa.
inline size_t cmd_set_packet_type_lora(CmdBuf& b) {
  b = {0x8A, 0x01};
  return 2;
}
// SetRfFrequency: reg = freq * 2^25 / 32 MHz.
inline uint32_t rf_freq_reg(uint32_t freq_hz) {
  return static_cast<uint32_t>(
      (static_cast<uint64_t>(freq_hz) << 25) / 32000000ull);
}
inline size_t cmd_set_rf_frequency(CmdBuf& b, uint32_t freq_hz) {
  uint32_t r = rf_freq_reg(freq_hz);
  b = {0x86, static_cast<uint8_t>(r >> 24), static_cast<uint8_t>(r >> 16),
       static_cast<uint8_t>(r >> 8), static_cast<uint8_t>(r)};
  return 5;
}
// SetPaConfig for SX1262 at the +14 dBm optimal setting
// (datasheet Table 13-21: paDutyCycle 0x02, hpMax 0x02, deviceSel
// 0x00 = SX1262, paLut 0x01); SetTxParams then sets 10 dBm.
inline size_t cmd_set_pa_config(CmdBuf& b) {
  b = {0x95, 0x02, 0x02, 0x00, 0x01};
  return 5;
}
// SetTxParams: power (dBm, two's complement), ramp time
// 0x04 = 200 us.
inline size_t cmd_set_tx_params(CmdBuf& b, int8_t power_dbm) {
  b = {0x8E, static_cast<uint8_t>(power_dbm), 0x04};
  return 3;
}
inline size_t cmd_set_buffer_base_address(CmdBuf& b) {
  b = {0x8F, 0x00, 0x00};
  return 3;
}
// SetModulationParams (LoRa): SF, BW code, CR, LDRO.
// BW codes (datasheet Table 13-47, non-linear; RadioLib
// SX126x_commands.h agrees): 0x04=125k, 0x05=250k, 0x06=500k.
// The previous 0x08 meant 10.4 kHz: SF11 symbol 197 ms, so CAD
// and TX never finished inside their timeouts (found
// 2026-12-14 by standalone sequence test vs RadioLib).
inline uint8_t bw_code(uint32_t bw_hz) {
  if (bw_hz <= 125000) return 0x04;
  if (bw_hz <= 250000) return 0x05;
  return 0x06;
}
inline size_t cmd_set_modulation_params(CmdBuf& b, const Sx1262Params& p) {
  // LDRO required when symbol time > 16 ms; SF9/BW125 = 4.096 ms.
  uint8_t ldro = (p.sf >= 11 && p.bw_hz <= 125000) ? 1 : 0;
  b = {0x8B, p.sf, bw_code(p.bw_hz), p.cr, ldro};
  return 5;
}
// SetPacketParams (LoRa): preamble(2), explicit header, payload len,
// CRC on, standard IQ.
inline size_t cmd_set_packet_params(CmdBuf& b, const Sx1262Params& p,
                                    uint8_t payload_len) {
  b = {0x8C,
       static_cast<uint8_t>(p.preamble >> 8),
       static_cast<uint8_t>(p.preamble & 0xFF),
       0x00,
       payload_len,
       0x01,
       0x00};
  return 7;
}
// SetDioIrqParams: irq mask, DIO1 mask, DIO2 mask, DIO3 mask (BE16).
inline size_t cmd_set_dio_irq_params(CmdBuf& b, uint16_t irq_mask,
                                     uint16_t dio1_mask) {
  b = {0x08,
       static_cast<uint8_t>(irq_mask >> 8),
       static_cast<uint8_t>(irq_mask & 0xFF),
       static_cast<uint8_t>(dio1_mask >> 8),
       static_cast<uint8_t>(dio1_mask & 0xFF),
       0x00, 0x00, 0x00, 0x00};
  return 9;
}
inline size_t cmd_clear_irq(CmdBuf& b, uint16_t mask = 0x03FF) {
  b = {0x02, static_cast<uint8_t>(mask >> 8),
       static_cast<uint8_t>(mask & 0xFF)};
  return 3;
}
// GetIrqStatus: opcode + 3 NOP; reply bytes 2..3 are the IRQ reg.
inline size_t cmd_get_irq_status(CmdBuf& b) {
  b = {0x12, 0x00, 0x00, 0x00};
  return 4;
}
// SetTx / SetRx / SetCad with 24-bit timeout (15.625 us units;
// 0 = no timeout for SetTx, continuous for SetRx is 0xFFFFFF).
inline size_t cmd_set_tx(CmdBuf& b, uint32_t timeout = 0) {
  b = {0x83, static_cast<uint8_t>(timeout >> 16),
       static_cast<uint8_t>(timeout >> 8), static_cast<uint8_t>(timeout)};
  return 4;
}
inline size_t cmd_set_cad(CmdBuf& b) {
  b = {0xC5};
  return 1;
}
// SetRx: 24-bit timeout (15.625 us units); 0xFFFFFF = continuous.
inline size_t cmd_set_rx(CmdBuf& b, uint32_t timeout = 0xFFFFFF) {
  b = {0x82, static_cast<uint8_t>(timeout >> 16),
       static_cast<uint8_t>(timeout >> 8), static_cast<uint8_t>(timeout)};
  return 4;
}
// GetStatus: opcode + NOP; reply byte 1 = status (chip mode bits 6:4,
// command status bits 3:1).
inline size_t cmd_get_status(CmdBuf& b) {
  b = {0xC0, 0x00};
  return 2;
}
// GetRxBufferStatus: opcode + 3 NOP; reply bytes 2..3 =
// payload length, RX start buffer pointer.
inline size_t cmd_get_rx_buffer_status(CmdBuf& b) {
  b = {0x13, 0x00, 0x00, 0x00};
  return 4;
}
// ReadBuffer header: opcode, offset, NOP; payload follows.
inline size_t cmd_read_buffer_head(CmdBuf& b, uint8_t offset) {
  b = {0x1E, offset, 0x00};
  return 3;
}
// GetPacketStatus: opcode + 4 NOP; reply bytes 2..4 =
// RssiPkt, SnrPkt, SignalRssiPkt (LoRa).
inline size_t cmd_get_packet_status(CmdBuf& b) {
  b = {0x14, 0x00, 0x00, 0x00, 0x00};
  return 5;
}
// SetCadParams: 4 symbols, detPeak/detMin for SF11 (AN1200.48-style
// values; to be confirmed on air -- a false "busy" only delays TX up
// to the caller's cap, a missed detection risks a collision),
// CAD_ONLY exit, timeout 0.
inline size_t cmd_set_cad_params(CmdBuf& b, uint8_t sf) {
  uint8_t det_peak = static_cast<uint8_t>(sf + 13);  // RadioLib
  b = {0x88, 0x03, det_peak, 10, 0x00, 0x00, 0x00, 0x00};  // 8 symb
  return 8;
}
// SetDio2AsRfSwitchCtrl: enable.
inline size_t cmd_set_dio2_rf_switch(CmdBuf& b) {
  b = {0x9D, 0x01};
  return 2;
}
// SetDio3AsTcxoCtrl: voltage code + 24-bit delay (15.625 us units).
// 5 ms = 320 units.
inline size_t cmd_set_dio3_tcxo(CmdBuf& b, uint8_t voltage_code) {
  b = {0x97, voltage_code, 0x00, 0x01, 0x40};
  return 5;
}
// Calibrate: all blocks (0x7F).  Must run in STDBY_RC; BUSY high
// while running (~3.5 ms).
inline size_t cmd_calibrate(CmdBuf& b) {
  b = {0x89, 0x7F};
  return 2;
}
// CalibrateImage for 902-928 MHz: 0xE1, 0xE9 (datasheet 9.2.1).
inline size_t cmd_calibrate_image_jp(CmdBuf& b) {
  b = {0x98, 0xE1, 0xE9};
  return 3;
}
// SetRegulatorMode: 0x01 = DC-DC + LDO (Wio-SX1262 has the inductor;
// RadioLib's begin enables DC-DC by default on this board class).
inline size_t cmd_set_regulator_dc_dc(CmdBuf& b) {
  b = {0x96, 0x01};
  return 2;
}
// SetRxTxFallbackMode: STDBY_XOSC (0x30) so the TCXO stays warm and
// the next CAD/TX starts without crystal restart delay.
inline size_t cmd_set_fallback_rc(CmdBuf& b) {
  b = {0x93, 0x20};  // STDBY_RC, RadioLib default
  return 2;
}
// WriteRegister header (address BE16) -- caller appends data.
inline size_t cmd_write_register_head(CmdBuf& b, uint16_t addr) {
  b = {0x0D, static_cast<uint8_t>(addr >> 8),
       static_cast<uint8_t>(addr & 0xFF)};
  return 3;
}
// LoRa sync word register 0x0740: nibble encoding
// MSB=(sw&0xF0)|0x04, LSB=((sw&0x0F)<<4)|0x04 (0x12->0x1424,
// 0x34->0x3444, Meshtastic 0x2B->0x24B4).
inline uint16_t sync_word_reg(uint8_t sw) {
  uint16_t msb = static_cast<uint16_t>((sw & 0xF0) | 0x04);
  uint16_t lsb = static_cast<uint16_t>(((sw & 0x0F) << 4) | 0x04);
  return static_cast<uint16_t>((msb << 8) | lsb);
}
// OCP register 0x08E7: value = limit_mA / 2.5 (140 mA -> 56).
inline uint8_t ocp_reg_value(float limit_ma) {
  float v = limit_ma / 2.5f;
  if (v > 255.0f) v = 255.0f;
  return static_cast<uint8_t>(v);
}

// IRQ bits (datasheet Table 13-29).
inline constexpr uint16_t kIrqTxDone = 0x0001;
inline constexpr uint16_t kIrqRxDone = 0x0002;
inline constexpr uint16_t kIrqCadDone = 0x0080;
inline constexpr uint16_t kIrqCadDetected = 0x0100;
inline constexpr uint16_t kIrqTimeout = 0x0200;
inline constexpr uint16_t kIrqHeaderValid = 0x0010;
inline constexpr uint16_t kIrqHeaderErr = 0x0020;
inline constexpr uint16_t kIrqCrcErr = 0x0040;

// LoRa airtime estimate (explicit header, CRC on), milliseconds.
inline double airtime_ms(const Sx1262Params& p, size_t payload_len) {
  double tsym_ms = std::pow(2.0, p.sf) / (p.bw_hz / 1000.0);
  double t_preamble = (p.preamble + 4.25) * tsym_ms;
  double numerator = 8.0 * payload_len - 4.0 * p.sf + 28.0 + 16.0;
  double denom = 4.0 * p.sf;  // LDRO off
  double payload_symb =
      8.0 + std::max(std::ceil(numerator / denom) * (p.cr + 4), 0.0);
  return t_preamble + payload_symb * tsym_ms;
}

}  // namespace jpeq_send
