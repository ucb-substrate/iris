// Two-chip DMA mode test. Chip 1's UCIe0 is in DMA mode and chip 2's UCIe1 is
// in AXI4 mode. Chip 1 builds raw AXI4 frames in memory, sends them with the
// DMA engine, and captures the frames that come back: it reads chip 2's memory
// with AR, writes it with AW/W, and times both.
//
// Needs both links built with protocols TL, AXI4 and DMA, in that order. Frame
// layouts are the AXI4 protocol's default format, as printed at elaboration.

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <riscv-pk/encoding.h>
#include "mmio.h"
#include "router.h"
#include "ucie.h"

#define UCIE0_REG_BASE 0x200000UL
#define UCIE1_REG_BASE 0x208000UL

// Not in ucie.h, whose links carry TL only
#define UCIE_PROTOCOL_SEL 0x11000UL
#define PROTOCOL_AXI4 1
#define PROTOCOL_DMA 2
#define UCIE_DMA_REGS (0x12000UL + PROTOCOL_DMA * 0x1000UL)

// UcieDma.regNames order
enum {
  DMA_RX_BASE, DMA_RX_SIZE, DMA_RX_BYTES_PER_PACKET, DMA_RX_STRIDE, DMA_RX_RING,
  DMA_RX_ENABLE, DMA_RX_MATCH_MASK, DMA_RX_MATCH_PATTERN, DMA_RX_COUNT,
  DMA_RX_DROPPED, DMA_RX_DONE, DMA_RX_OVERFLOW, DMA_RX_BUS_ERROR, DMA_TX_BASE,
  DMA_TX_COUNT, DMA_TX_GAP, DMA_TX_VALID_PATTERN, DMA_TX_GO, DMA_TX_BUSY,
  DMA_TX_SENT, DMA_TX_BUS_ERROR
};

#define TAG_AW 0
#define TAG_W 1
#define TAG_AR 2
#define TAG_B 3
#define TAG_R 4

#define BEAT_BYTES 32
#define PACKET_BYTES 64
#define PACKET_WORDS (PACKET_BYTES / 8)
#define TOTAL_BYTES 1024
#define MAX_PACKETS (2 * TOTAL_BYTES / BEAT_BYTES)
#define TIMEOUT_CYCLES 50000

#define READY_MAGIC 0x52454144595f4158ULL
#define DONE_MAGIC 0x444f4e455f444d41ULL

typedef struct { uint64_t w[PACKET_WORDS]; } packet_t;

// Chip 2's memory; chip 1 uses the same addresses, since both run this binary
static uint64_t src[TOTAL_BYTES / 8] __attribute__((aligned(64)));
static uint64_t dst[TOTAL_BYTES / 8] __attribute__((aligned(64)));
static volatile uint64_t ready_flag __attribute__((aligned(64)));
static volatile uint64_t done_flag __attribute__((aligned(64)));
static volatile uint64_t last_run_id __attribute__((aligned(64)));

// Chip 1's DMA buffers
static packet_t tx_buf[MAX_PACKETS] __attribute__((aligned(64)));
static packet_t rx_buf[MAX_PACKETS] __attribute__((aligned(64)));

static uint64_t pattern(uint64_t i, uint64_t run_id) {
  return (0xa5a5000000000000ULL ^ (i * 0x9e3779b97f4a7c15ULL)) + run_id;
}

// ------------------------------------------------------------------- frames

// Fields are at most 64 bits, so they span at most two words
static void set_bits(packet_t *p, int lo, int width, uint64_t v) {
  uint64_t mask = width == 64 ? ~0ULL : (1ULL << width) - 1;
  int w = lo / 64, s = lo % 64;
  v &= mask;
  p->w[w] = (p->w[w] & ~(mask << s)) | (v << s);
  if (s && s + width > 64)
    p->w[w + 1] = (p->w[w + 1] & ~(mask >> (64 - s))) | (v >> (64 - s));
}

static uint64_t get_bits(const packet_t *p, int lo, int width) {
  uint64_t mask = width == 64 ? ~0ULL : (1ULL << width) - 1;
  int w = lo / 64, s = lo % 64;
  uint64_t v = p->w[w] >> s;
  if (s && s + width > 64) v |= p->w[w + 1] << (64 - s);
  return v & mask;
}

static void clear(packet_t *p) {
  for (int i = 0; i < PACKET_WORDS; i++) p->w[i] = 0;
}

// rCredits returns credits for the B/R pool, one per response beat this asks for
static void ax_frame(packet_t *p, int tag, uint64_t id, uint64_t addr, uint64_t beats, uint64_t rCredits) {
  clear(p);
  set_bits(p, 0, 3, tag);
  set_bits(p, 19, 2, 1);  // burst INCR
  set_bits(p, 21, 3, 5);  // size: 32 bytes
  set_bits(p, 24, 8, beats - 1);
  set_bits(p, 32, 64, addr);
  set_bits(p, 96, 8, id);
  set_bits(p, 104, 6, rCredits);
  set_bits(p, 116, 1, 1);  // creditValid
  set_bits(p, 117, 1, 1);  // beatValid
}

static void w_frame(packet_t *p, const uint64_t *data, uint32_t strb, int last) {
  clear(p);
  set_bits(p, 0, 3, TAG_W);
  set_bits(p, 3, 1, last);
  set_bits(p, 4, 32, strb);
  for (int i = 0; i < BEAT_BYTES / 8; i++) set_bits(p, 36 + 64 * i, 64, data[i]);
  set_bits(p, 305, 1, 1);
}

typedef struct { int valid, tag, id, resp, last; uint64_t data[BEAT_BYTES / 8]; } response_t;

static response_t decode(const packet_t *p) {
  response_t r;
  r.tag = get_bits(p, 0, 3);
  if (r.tag == TAG_R) {
    r.valid = get_bits(p, 283, 1);
    r.last = get_bits(p, 3, 1);
    r.resp = get_bits(p, 4, 2);
    for (int i = 0; i < BEAT_BYTES / 8; i++) r.data[i] = get_bits(p, 6 + 64 * i, 64);
    r.id = get_bits(p, 262, 8);
  } else {
    r.valid = get_bits(p, 26, 1);
    r.resp = get_bits(p, 3, 2);
    r.id = get_bits(p, 5, 8);
    r.last = 1;
  }
  return r;
}

// --------------------------------------------------------------------- DMA

static uint64_t dma_read(int reg) { return reg_read64(UCIE0_REG_BASE + UCIE_DMA_REGS + reg * 8); }
static void dma_write(int reg, uint64_t v) { reg_write64(UCIE0_REG_BASE + UCIE_DMA_REGS + reg * 8, v); }

static void arm_rx(int tag) {
  dma_write(DMA_RX_ENABLE, 0);
  dma_write(DMA_RX_BASE, (uint64_t)rx_buf);
  dma_write(DMA_RX_SIZE, sizeof(rx_buf));
  dma_write(DMA_RX_BYTES_PER_PACKET, PACKET_BYTES);
  dma_write(DMA_RX_STRIDE, PACKET_BYTES);
  dma_write(DMA_RX_MATCH_MASK, 0x7);
  dma_write(DMA_RX_MATCH_PATTERN, tag);
  dma_write(DMA_RX_ENABLE, 1);
}

static void send(int n) {
  __sync_synchronize();
  dma_write(DMA_TX_BASE, (uint64_t)tx_buf);
  dma_write(DMA_TX_COUNT, n);
  dma_write(DMA_TX_GAP, 0);
  dma_write(DMA_TX_GO, 1);
}

// Cycles until n records are in, or 0 on a timeout
static uint64_t wait_rx(uint64_t start, uint64_t n, uint64_t timeout) {
  while (dma_read(DMA_RX_COUNT) < n) {
    if (rdcycle() - start > timeout) return 0;
  }
  return rdcycle() - start;
}

static void wait_quiet(void) {
  uint64_t last = ~0ULL;
  for (int still = 0; still < 8;) {
    uint64_t n = dma_read(DMA_RX_COUNT);
    still = n == last ? still + 1 : 0;
    last = n;
    for (volatile int i = 0; i < 200; i++);
  }
}

static void fail(const char *msg) {
  printf("Chip 1: FAIL: %s (rxCount %lu, dropped %lu, txSent %lu, rxBusError %lu, txBusError %lu)\n",
         msg, dma_read(DMA_RX_COUNT), dma_read(DMA_RX_DROPPED), dma_read(DMA_TX_SENT),
         dma_read(DMA_RX_BUS_ERROR), dma_read(DMA_TX_BUS_ERROR));
  exit(1);
}

static void print_rate(const char *what, uint64_t bytes, uint64_t cycles) {
  uint64_t x100 = bytes * 100 / cycles;
  printf("Chip 1: %s: %lu bytes in %lu cycles, %lu.%02lu B/cycle (%lu MB/s at 500 MHz)\n",
         what, bytes, cycles, x100 / 100, x100 % 100, bytes * 500 / cycles);
}

// Reads one 64-bit word of chip 2's memory
static int remote_read64(uint64_t addr, uint64_t *v, uint64_t id, uint64_t timeout) {
  arm_rx(TAG_R);
  ax_frame(&tx_buf[0], TAG_AR, id, addr & ~(uint64_t)(BEAT_BYTES - 1), 1, 1);
  send(1);
  if (!wait_rx(rdcycle(), 1, timeout)) return 0;
  response_t r = decode(&rx_buf[0]);
  if (!r.valid || r.id != (int)id || r.resp != 0) return 0;
  *v = r.data[(addr % BEAT_BYTES) / 8];
  return 1;
}

// ------------------------------------------------------------------- chip 1

static void read_run(int beats) {
  int n = TOTAL_BYTES / (beats * BEAT_BYTES);
  for (int i = 0; i < n; i++)
    ax_frame(&tx_buf[i], TAG_AR, i, (uint64_t)src + i * beats * BEAT_BYTES, beats, beats);
  arm_rx(TAG_R);
  for (int i = 0; i < TOTAL_BYTES / BEAT_BYTES; i++) clear(&rx_buf[i]);

  printf("Chip 1: reading with %d ARs\n", n);
  uint64_t start = rdcycle();
  send(n);
  uint64_t cycles = wait_rx(start, TOTAL_BYTES / BEAT_BYTES, TIMEOUT_CYCLES);
  uint64_t dropped = dma_read(DMA_RX_DROPPED);
  if (!cycles) fail("read run timed out");
  if (dropped) fail("read run dropped R frames");

  // Beats of one burst arrive in order; bursts may not
  int next[256] = {0};
  for (int k = 0; k < TOTAL_BYTES / BEAT_BYTES; k++) {
    response_t r = decode(&rx_buf[k]);
    if (!r.valid || r.tag != TAG_R || r.resp != 0 || r.id >= n) fail("bad R frame");
    int beat = next[r.id]++;
    if (r.last != (beat == beats - 1)) fail("R last in the wrong place");
    uint64_t word = (uint64_t)(r.id * beats + beat) * (BEAT_BYTES / 8);
    for (int i = 0; i < BEAT_BYTES / 8; i++) {
      if (r.data[i] != pattern(word + i, 0)) {
        printf("Chip 1: word %lu: got 0x%016lx, want 0x%016lx\n", word + i, r.data[i], pattern(word + i, 0));
        fail("read data mismatch");
      }
    }
  }
  char what[64];
  snprintf(what, sizeof(what), "AXI4 read, %d-beat bursts", beats);
  print_rate(what, TOTAL_BYTES, cycles);
  wait_quiet();
}

// AW/W packets that write `bytes` of data to addr; returns the packet count
static int write_packets(uint64_t addr, const uint64_t *data, int bytes, int beats, int id0) {
  int k = 0;
  for (int off = 0, id = id0; off < bytes; off += beats * BEAT_BYTES, id++) {
    ax_frame(&tx_buf[k++], TAG_AW, id, addr + off, beats, 1);
    for (int b = 0; b < beats; b++)
      w_frame(&tx_buf[k++], data + (off + b * BEAT_BYTES) / 8, 0xffffffff, b == beats - 1);
  }
  return k;
}

static void write_run(int beats, uint64_t run_id) {
  static uint64_t data[TOTAL_BYTES / 8];
  for (int i = 0; i < TOTAL_BYTES / 8; i++) data[i] = pattern(i, run_id);
  int bursts = TOTAL_BYTES / (beats * BEAT_BYTES);
  int n = write_packets((uint64_t)dst, data, TOTAL_BYTES, beats, 0);
  arm_rx(TAG_B);

  printf("Chip 1: writing with %d AW/W frames\n", n);
  uint64_t start = rdcycle();
  send(n);
  uint64_t cycles = wait_rx(start, bursts, TIMEOUT_CYCLES);
  if (!cycles) fail("write run timed out");
  if (dma_read(DMA_RX_DROPPED)) fail("write run dropped B frames");
  for (int k = 0; k < bursts; k++) {
    response_t r = decode(&rx_buf[k]);
    if (!r.valid || r.tag != TAG_B || r.resp != 0 || r.id >= bursts) fail("bad B frame");
  }
  char what[64];
  snprintf(what, sizeof(what), "AXI4 write, %d-beat bursts", beats);
  print_rate(what, TOTAL_BYTES, cycles);
  wait_quiet();
}

// One 8-byte write, with its strobe in the word's lanes
static void remote_write64(uint64_t addr, uint64_t v) {
  uint64_t beat[BEAT_BYTES / 8] = {0};
  int lane = (addr % BEAT_BYTES) / 8;
  beat[lane] = v;
  ax_frame(&tx_buf[0], TAG_AW, 0, addr, 1, 1);
  set_bits(&tx_buf[0], 21, 3, 3);  // size: 8 bytes
  w_frame(&tx_buf[1], beat, 0xffu << (lane * 8), 1);
  arm_rx(TAG_B);
  send(2);
  if (!wait_rx(rdcycle(), 1, TIMEOUT_CYCLES)) fail("single write got no B");
  wait_quiet();
}

static void dma_chip(void) {
  setup_ucie(UCIE0_REG_BASE);
  reg_write64(UCIE0_REG_BASE + UCIE_PROTOCOL_SEL, PROTOCOL_DMA);
  reg_write64(UCIE0_REG_BASE + UCIE_MAINBAND_MODE, UCIE_BAND_MODE_TL);
  reset_datapath(UCIE0_REG_BASE);
  printf("Chip 1: UCIe0 in DMA mode\n");

  // Poll chip 2's ready flag over the link; frames sent before it is up are lost
  uint64_t v = 0;
  int tries = 0;
  uint64_t t0 = rdcycle();
  while (v != READY_MAGIC) {
    if (++tries > 200) fail("chip 2 never became ready");
    if (!remote_read64((uint64_t)&ready_flag, &v, tries & 0xff, 20000)) {
      wait_quiet();
      v = 0;
    }
  }
  printf("Chip 1: chip 2 is ready after %d tries, %lu cycles\n", tries, rdcycle() - t0);

  // Round trip of one 32-byte read: DMA fetch, link, chip 2's memory, link, DMA store
  uint64_t start = rdcycle();
  if (!remote_read64((uint64_t)&src[0], &v, 1, TIMEOUT_CYCLES) || v != pattern(0, 0)) fail("single read");
  printf("Chip 1: one 32-byte AXI4 read round trip: %lu cycles\n", rdcycle() - start);
  wait_quiet();

  read_run(1);
  read_run(8);

  write_run(1, 1);
  write_run(8, 2);
  remote_write64((uint64_t)&last_run_id, 2);
  remote_write64((uint64_t)&done_flag, DONE_MAGIC);
  printf("Chip 1: passed\n");
}

// ------------------------------------------------------------------- chip 2

static void axi_chip(void) {
  for (int i = 0; i < TOTAL_BYTES / 8; i++) {
    src[i] = pattern(i, 0);
    dst[i] = 0;
  }
  done_flag = 0;
  last_run_id = 0;

  setup_ucie(UCIE1_REG_BASE);
  reg_write64(UCIE1_REG_BASE + UCIE_PROTOCOL_SEL, PROTOCOL_AXI4);
  reg_write64(UCIE1_REG_BASE + UCIE_MAINBAND_MODE, UCIE_BAND_MODE_TL);
  reset_datapath(UCIE1_REG_BASE);
  __sync_synchronize();
  ready_flag = READY_MAGIC;
  printf("Chip 2: UCIe1 in AXI4 mode, waiting for chip 1\n");

  while (done_flag != DONE_MAGIC);
  __sync_synchronize();
  uint64_t run_id = last_run_id;
  for (int i = 0; i < TOTAL_BYTES / 8; i++) {
    if (dst[i] != pattern(i, run_id)) {
      printf("Chip 2: FAIL: dst word %d is 0x%016lx, want 0x%016lx\n", i, dst[i], pattern(i, run_id));
      exit(1);
    }
  }
  printf("Chip 2: chip 1's %d-byte write landed (run %lu)\n", TOTAL_BYTES, run_id);
  printf("Chip 2: passed\n");
}

int main(void) {
  uint64_t chip_id = reg_read64(CHIP_ID_ADDR);
  if (chip_id == 1) dma_chip();
  else if (chip_id == 2) axi_chip();
  else {
    printf("Chip %lu: unexpected chip ID\n", chip_id);
    exit(1);
  }
  return 0;
}
