// Unit tests for lincstation_leds.c. The daemon source is included directly,
// with its kernel paths pointed at a temporary directory and the libi2c calls
// replaced by a fake controller that, like the real one, silently drops
// commands that arrive too soon after the previous one.
#include <stdio.h>

static char diskstats_path[128], net_dev_path[128], class_net_path[128];
#define PROC_DISKSTATS diskstats_path
#define PROC_NET_DEV net_dev_path
#define SYS_CLASS_NET class_net_path
#define main leds_main
#include "../lincstation_leds.c"
#undef main

#include <sys/stat.h>

static int failures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
      failures++; \
    } \
  } while (0)

// Fake controller
static int regs[256];
static int lit[2];            // LED bits for the 0xA0/0xB0 and 0xA1/0xB1 banks
static int writes, dropped;
static int lose_writes;       // silently lose this many writes
static int fail_writes;       // fail this many writes with an error
static double last_command = -1e9;

static int too_soon(void) {
  double now = now_us();
  int result = now - last_command < I2C_COMMAND_DELAY_US;

  last_command = now;
  dropped += result;
  return result;
}

__s32 i2c_smbus_read_byte(int file) {
  (void)file;
  too_soon();
  return 0;
}

__s32 i2c_smbus_read_byte_data(int file, __u8 reg) {
  (void)file;
  too_soon();
  return regs[reg];
}

__s32 i2c_smbus_write_byte_data(int file, __u8 reg, __u8 value) {
  (void)file;
  writes++;
  if (too_soon()) return 0;
  if (fail_writes > 0) {
    fail_writes--;
    errno = EIO;
    return -1;
  }
  if (lose_writes > 0) {
    lose_writes--;
    return 0;
  }
  if (reg == 0xA0 || reg == 0xA1) lit[reg & 1] |= value;
  else if (reg == 0xB0 || reg == 0xB1) lit[reg & 1] &= ~value;
  else regs[reg] = value;
  return 0;
}

static void set_blinking(void) {
  for (int reg = 0x52; reg <= 0x5E; reg += 2) regs[reg] = 1;
}

static int blinking(void) {
  int count = 0;
  for (int reg = 0x52; reg <= 0x5E; reg += 2) count += regs[reg] != 0;
  return count;
}

static void test_blinking(void) {
  set_blinking();
  writes = 0;
  CHECK(disable_blinking() == 0);
  CHECK(blinking() == 0);
  CHECK(writes == 7);

  // Lost writes are noticed and only those registers are retried
  set_blinking();
  writes = 0;
  lose_writes = 3;
  CHECK(disable_blinking() == 0);
  CHECK(blinking() == 0);
  CHECK(writes == 10);

  // Gives up if the controller never accepts the writes
  set_blinking();
  lose_writes = 1000;
  CHECK(disable_blinking() == -1);
  lose_writes = 0;
}

static void update(disk_stats_t *disks, int num_disks) {
  update_disk_leds(disks, num_disks);
  flush_leds();
}

static void test_led_writes(void) {
  disk_stats_t disk = {"sda", 0, 0, 0, 0.0, 10.0, 1};

  lit[0] = lit[1] = 0xFF;
  turn_off_all_leds();
  CHECK(lit[0] == 0x03);  // bits 0 and 1 are the power button's
  CHECK(lit[1] == 0);

  writes = 0;
  update(&disk, 1);
  CHECK(lit[0] == (0x03 | HDD0_WHITE));
  CHECK(writes == 1);
  update(&disk, 1);
  CHECK(writes == 1);  // unchanged, nothing sent

  disk.utilization_percent = 90.0;
  update(&disk, 1);
  CHECK(lit[0] == (0x03 | HDD0_RED));
  CHECK(writes == 3);

  // A failed write is repeated on the next update
  disk.is_active = 0;
  fail_writes = 1;
  update(&disk, 1);
  CHECK(lit[0] == (0x03 | HDD0_RED));
  update(&disk, 1);
  CHECK(lit[0] == 0x03);
}

// LEDs in a bank change together, not one after another
static void test_led_batching(void) {
  disk_stats_t disks[] = {
    {"nvme0n1", 0, 0, 0, 0.0, 10.0, 1},
    {"nvme1n1", 0, 0, 0, 0.0, 10.0, 1},
    {"nvme2n1", 0, 0, 0, 0.0, 90.0, 1},
    {"nvme3n1", 0, 0, 0, 0.0, 10.0, 1}
  };

  turn_off_all_leds();
  writes = 0;
  update(disks, 4);
  CHECK(lit[1] == (NVME0_WHITE | NVME1_WHITE | NVME2_RED | NVME3_WHITE));
  CHECK(writes == 1);

  for (int i = 0; i < 4; i++) disks[i].is_active = 0;
  update(disks, 4);
  CHECK(lit[1] == 0);
  CHECK(writes == 2);
}

static void write_file(const char *path, const char *text) {
  FILE *fp = fopen(path, "w");

  if (!fp || fputs(text, fp) < 0 || fclose(fp) != 0) {
    perror(path);
    exit(1);
  }
}

static void sample_disk(disk_stats_t *disk, int sectors, unsigned int io_ms,
                        double elapsed_us) {
  char text[128];

  snprintf(text, sizeof(text), "   8 0 sda 1 0 %d 1 1 0 8 1 0 %u 2\n",
           sectors, io_ms);
  write_file(diskstats_path, text);
  read_disk_stats(disk, 1, elapsed_us);
}

static void test_disk_utilization(void) {
  disk_stats_t disk = {"sda", 0, 0, 0, 0.0, 0.0, 0};

  // The counter wraps during the first window
  sample_disk(&disk, 8, 4294967196u, 0);
  CHECK(!disk.is_active);  // first sample is only a baseline

  // Busy for a whole 200 ms sample, but only for 25% of the 1.2 s window
  sample_disk(&disk, 16, 100, 200000);
  CHECK(disk.is_active);
  CHECK(disk.utilization_percent == 0.0);
  sample_disk(&disk, 16, 100, 400000);
  CHECK(!disk.is_active);
  sample_disk(&disk, 24, 200, 600000);
  CHECK(disk.utilization_percent > 24.9 && disk.utilization_percent < 25.1);

  // Sustained load, averaged over the next window only
  sample_disk(&disk, 32, 700, 500000);
  sample_disk(&disk, 40, 1100, 500000);
  CHECK(disk.utilization_percent > 89.9 && disk.utilization_percent < 90.1);
}

static void write_net_dev(int lo, int eth0, int eth1, int br0) {
  char text[1024];

  snprintf(text, sizeof(text),
           "Inter-|   Receive  |  Transmit\n"
           " face |bytes packets|bytes packets\n"
           "    lo: %d 0 0 0 0 0 0 0 5 0 0 0 0 0 0 0\n"
           "  eth0: %d 0 0 0 0 0 0 0 5 0 0 0 0 0 0 0\n"
           "  eth1: %d 0 0 0 0 0 0 0 5 0 0 0 0 0 0 0\n"
           "   br0: %d 0 0 0 0 0 0 0 5 0 0 0 0 0 0 0\n", lo, eth0, eth1, br0);
  write_file(net_dev_path, text);
}

static void make_dir(const char *parent, const char *name) {
  char path[256];

  snprintf(path, sizeof(path), "%s/%s", parent, name);
  if (mkdir(path, 0755) < 0) {
    perror(path);
    exit(1);
  }
}

static void test_network(void) {
  network_stats_t network = {0};

  make_dir(class_net_path, "lo");
  make_dir(class_net_path, "lo/device");  // "lo" is skipped by name as well
  make_dir(class_net_path, "eth0");
  make_dir(class_net_path, "eth0/device");
  make_dir(class_net_path, "eth1");
  make_dir(class_net_path, "eth1/device");
  make_dir(class_net_path, "br0");

  write_net_dev(1, 100, 200, 300);
  read_network_stats(&network);
  CHECK(!network.is_active);  // first sample is only a baseline
  CHECK(network.num_interfaces == 2);

  read_network_stats(&network);
  CHECK(!network.is_active);  // several interfaces, none changed

  write_net_dev(2, 100, 200, 301);
  read_network_stats(&network);
  CHECK(!network.is_active);  // only loopback and the bridge changed

  write_net_dev(2, 100, 201, 301);
  read_network_stats(&network);
  CHECK(network.is_active);
  CHECK(strcmp(network.active_name, "eth1") == 0);

  read_network_stats(&network);
  CHECK(!network.is_active);
}

int main(void) {
  char dir[] = "/tmp/test_leds.XXXXXX";
  char command[64];

  if (!mkdtemp(dir)) {
    perror("mkdtemp");
    return 1;
  }
  snprintf(diskstats_path, sizeof(diskstats_path), "%s/diskstats", dir);
  snprintf(net_dev_path, sizeof(net_dev_path), "%s/net_dev", dir);
  snprintf(class_net_path, sizeof(class_net_path), "%s/net", dir);
  make_dir(dir, "net");

  test_blinking();
  test_led_writes();
  test_led_batching();
  test_disk_utilization();
  test_network();
  CHECK(dropped == 0);  // every command waited for the controller

  snprintf(command, sizeof(command), "rm -rf %s", dir);
  if (system(command) != 0) failures++;

  if (failures) {
    fprintf(stderr, "test_leds: %d check(s) failed\n", failures);
    return 1;
  }
  printf("test_leds: OK\n");
  return 0;
}
