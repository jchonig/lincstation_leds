#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>
#include <i2c/smbus.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <limits.h>

// I2C device address and bus
#define I2C_DEVICE_ADDR 0x26
#define MAX_I2C_BUS 20

// The controller silently drops commands that arrive back to back, so pause
// after each one. 50 ms is known to work; shorter pauses are untested.
#define I2C_COMMAND_DELAY_US 50000

// How many times to try turning blinking off before giving up
#define BLINK_OFF_ATTEMPTS 5

// Kernel interfaces (overridden by the tests)
#ifndef PROC_DISKSTATS
#define PROC_DISKSTATS "/proc/diskstats"
#endif
#ifndef PROC_NET_DEV
#define PROC_NET_DEV "/proc/net/dev"
#endif
#ifndef SYS_CLASS_NET
#define SYS_CLASS_NET "/sys/class/net"
#endif

// LED control registers. The OFF register is +0x10 from the ON register.
#define LED_ON_REG_0    0xA0
#define LED_ON_REG_1    0xA1
#define LED_OFF_OFFSET  0x10

// LED bit masks
#define HDD0_WHITE      0x04
#define HDD0_RED        0x08
#define HDD1_WHITE      0x10
#define HDD1_RED        0x20
#define NETWORK_WHITE   0x40
#define NETWORK_RED     0x80
#define NVME0_WHITE     0x01
#define NVME0_RED       0x02
#define NVME1_WHITE     0x04
#define NVME1_RED       0x08
#define NVME2_WHITE     0x10
#define NVME2_RED       0x20
#define NVME3_WHITE     0x40
#define NVME3_RED       0x80

// Thresholds for activity levels
#define HIGH_UTILIZATION_THRESHOLD  70.0
#define ACTIVITY_SAMPLE_INTERVAL    1000000  // 1 second in microseconds

#define NUM_DISKS       6
#define MAX_INTERFACES  32

typedef enum { LED_UNKNOWN, LED_OFF, LED_WHITE, LED_RED } led_state_t;

typedef struct {
  const char *name;   // disk device name, or "network"
  int on_reg;
  int white_mask;
  int red_mask;
  int blink_reg;      // 1 = controller blinks the LED by itself, 0 = steady
  led_state_t state;  // what the controller was last told
} led_t;

typedef struct {
  char device_name[32];
  unsigned long long prev_read_sectors;
  unsigned long long prev_write_sectors;
  unsigned long long prev_read_time;
  unsigned long long prev_write_time;
  double utilization_percent;
  int is_active;
} disk_stats_t;

typedef struct {
  char name[32];
  unsigned long long prev_rx_bytes;
  unsigned long long prev_tx_bytes;
} interface_stats_t;

typedef struct {
  interface_stats_t interfaces[MAX_INTERFACES];
  int num_interfaces;
  char active_name[32];
  int is_active;
} network_stats_t;

// Global variables
static int i2c_fd = -1;
static int i2c_bus = -1;
static volatile int running = 1;
static int debug = 0;

static led_t leds[] = {
  {"sda",     LED_ON_REG_0, HDD0_WHITE,    HDD0_RED,    0x52, LED_UNKNOWN},
  {"sdb",     LED_ON_REG_0, HDD1_WHITE,    HDD1_RED,    0x54, LED_UNKNOWN},
  {"network", LED_ON_REG_0, NETWORK_WHITE, NETWORK_RED, 0x56, LED_UNKNOWN},
  {"nvme0n1", LED_ON_REG_1, NVME0_WHITE,   NVME0_RED,   0x58, LED_UNKNOWN},
  {"nvme1n1", LED_ON_REG_1, NVME1_WHITE,   NVME1_RED,   0x5A, LED_UNKNOWN},
  {"nvme2n1", LED_ON_REG_1, NVME2_WHITE,   NVME2_RED,   0x5C, LED_UNKNOWN},
  {"nvme3n1", LED_ON_REG_1, NVME3_WHITE,   NVME3_RED,   0x5E, LED_UNKNOWN}
};
#define NUM_LEDS ((int)(sizeof(leds) / sizeof(leds[0])))

// Function prototypes
int find_i2c_bus(void);
int init_i2c(void);
void cleanup_i2c(void);
void i2c_pause(void);
int write_i2c_register(int reg, int value);
int read_i2c_register(int reg);
int disable_blinking(void);
led_t *find_led(const char *name);
void set_led(led_t *led, led_state_t state);
void update_disk_leds(disk_stats_t *disks, int num_disks);
void update_network_led(network_stats_t *network);
int read_disk_stats(disk_stats_t *disks, int num_disks, double elapsed_us);
int is_physical_interface(const char *name);
int read_network_stats(network_stats_t *network);
void signal_handler(int signal);
void turn_off_all_leds(void);
double now_us(void);

// Signal handler for graceful shutdown
void signal_handler(int signal) {
  if (debug) printf("\nReceived signal %d, shutting down...\n", signal);
  running = 0;
}

// Find the I2C bus that has our LED controller
int find_i2c_bus(void) {
  char filename[32];
  int fd;
    
  for (int bus = 0; bus < MAX_I2C_BUS; bus++) {
    snprintf(filename, sizeof(filename), "/dev/i2c-%d", bus);
    fd = open(filename, O_RDWR);
        
    if (fd >= 0) {
      if (ioctl(fd, I2C_SLAVE, I2C_DEVICE_ADDR) >= 0) {
        // Try to read from the device using SMBus to verify it exists
        __s32 result = i2c_smbus_read_byte(fd);
        if (result >= 0 || errno == EAGAIN) {
          close(fd);
          i2c_pause();
          if (debug) printf("Found LED controller on I2C bus %d\n", bus);
          return bus;
        }
      }
      close(fd);
    }
  }
    
  fprintf(stderr, "LED controller not found on any I2C bus\n");
  return -1;
}

// Initialize I2C communication
int init_i2c(void) {
  char filename[32];
    
  i2c_bus = find_i2c_bus();
  if (i2c_bus < 0) {
    return -1;
  }
    
  snprintf(filename, sizeof(filename), "/dev/i2c-%d", i2c_bus);
  i2c_fd = open(filename, O_RDWR);
    
  if (i2c_fd < 0) {
    perror("Failed to open I2C device");
    return -1;
  }
    
  if (ioctl(i2c_fd, I2C_SLAVE, I2C_DEVICE_ADDR) < 0) {
    perror("Failed to set I2C slave address");
    cleanup_i2c();
    return -1;
  }
    
  if (debug) printf("I2C initialized successfully on bus %d\n", i2c_bus);
  return 0;
}

// Cleanup I2C resources
void cleanup_i2c(void) {
  if (i2c_fd >= 0) {
    close(i2c_fd);
    i2c_fd = -1;
  }
}

// Give the controller time to process a command, even if a signal arrives
void i2c_pause(void) {
  struct timespec delay = {0, I2C_COMMAND_DELAY_US * 1000L};

  while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {
  }
}

// Write to I2C register using SMBus
int write_i2c_register(int reg, int value) {
  __s32 result = i2c_smbus_write_byte_data(i2c_fd, reg, value);

  if (result < 0) {
    perror("Failed to write to I2C device via SMBus");
  }
  i2c_pause();

  return result < 0 ? -1 : 0;
}

// Read an I2C register using SMBus; returns its value, or -1 on error
int read_i2c_register(int reg) {
  __s32 result = i2c_smbus_read_byte_data(i2c_fd, reg);

  if (result < 0) {
    perror("Failed to read from I2C device via SMBus");
  }
  i2c_pause();

  return result < 0 ? -1 : result;
}

// Stop the controller from blinking the LEDs by itself. Writes can be lost
// without an error, so read each register back and retry those still set.
int disable_blinking(void) {
  int remaining = 0;

  for (int attempt = 0; attempt < BLINK_OFF_ATTEMPTS; attempt++) {
    remaining = 0;
    for (int i = 0; i < NUM_LEDS; i++) {
      // After the first pass, only rewrite registers that are still set
      if (attempt > 0 && read_i2c_register(leds[i].blink_reg) == 0) {
        continue;
      }
      write_i2c_register(leds[i].blink_reg, 0);
      if (read_i2c_register(leds[i].blink_reg) != 0) {
        remaining++;
      }
    }
    if (remaining == 0) {
      if (debug) printf("LED blinking turned off\n");
      return 0;
    }
  }

  fprintf(stderr, "Failed to turn off blinking for %d LED(s)\n", remaining);
  return -1;
}

// Find an LED by name
led_t *find_led(const char *name) {
  for (int i = 0; i < NUM_LEDS; i++) {
    if (strcmp(leds[i].name, name) == 0) {
      return &leds[i];
    }
  }
  return NULL;
}

// Set an LED, sending only the commands needed to change it
void set_led(led_t *led, led_state_t state) {
  int off_reg = led->on_reg + LED_OFF_OFFSET;
  int failed = 0;

  if (led->state == state) {
    return;
  }

  if (led->state == LED_WHITE || led->state == LED_UNKNOWN) {
    failed |= write_i2c_register(off_reg, led->white_mask) < 0;
  }
  if (led->state == LED_RED || led->state == LED_UNKNOWN) {
    failed |= write_i2c_register(off_reg, led->red_mask) < 0;
  }
  if (state == LED_WHITE) {
    failed |= write_i2c_register(led->on_reg, led->white_mask) < 0;
  } else if (state == LED_RED) {
    failed |= write_i2c_register(led->on_reg, led->red_mask) < 0;
  }

  // After an error, send everything again on the next update
  led->state = failed ? LED_UNKNOWN : state;
}

// Turn off all LEDs, whatever state they were last set to
void turn_off_all_leds(void) {
  if (debug) printf("Turning off all LEDs...\n");

  for (int i = 0; i < NUM_LEDS; i++) {
    leds[i].state = LED_UNKNOWN;
    set_led(&leds[i], LED_OFF);
  }
}

// Monotonic time in microseconds
double now_us(void) {
  struct timespec ts;

  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

// Read disk statistics from /proc/diskstats. elapsed_us is the time since the
// previous call, used to work out utilization.
int read_disk_stats(disk_stats_t *disks, int num_disks, double elapsed_us) {
  FILE *fp;
  char line[256];
  unsigned int major, minor;
  char device[32];
  unsigned long long reads, reads_merged, read_sectors, read_time;
  unsigned long long writes, writes_merged, write_sectors, write_time;
  unsigned long long io_in_progress, io_time, weighted_io_time;

  // see spec at https://www.kernel.org/doc/html/latest/admin-guide/iostats.html
  fp = fopen(PROC_DISKSTATS, "r");
  if (!fp) {
    perror("Failed to open /proc/diskstats");
    return -1;
  }
    
  while (fgets(line, sizeof(line), fp)) {
    int parsed = sscanf(
      line, "%u %u %s %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
      &major, &minor, device, &reads, &reads_merged, &read_sectors, &read_time,
      &writes, &writes_merged, &write_sectors, &write_time,
      &io_in_progress, &io_time, &weighted_io_time
    );
        
    if (parsed >= 14) {
      for (int i = 0; i < num_disks; i++) {
        if (strcmp(device, disks[i].device_name) == 0) {
          // Calculate utilization based on I/O time
          double time_diff = (double)(io_time - disks[i].prev_write_time);
          if (time_diff < 0) {
            // overflow
            time_diff += ULONG_MAX;
          }
          if (time_diff >= 0) {
            // time_diff converted from milliseconds to micros
            disks[i].utilization_percent =
              time_diff
              * 1000 // time_diff converted from milliseconds to micros
              / elapsed_us
              * 100.0; // convert to percentage
            if (disks[i].utilization_percent > 100.0) {
              disks[i].utilization_percent = 100.0;
            }
          } else if (time_diff <= 0) {
            // overflow
          }
                    
          // Check for activity (sectors read/written changed)
          disks[i].is_active =
            read_sectors != disks[i].prev_read_sectors
            ||
            write_sectors != disks[i].prev_write_sectors;
                    
          // Update previous values
          disks[i].prev_read_sectors = read_sectors;
          disks[i].prev_write_sectors = write_sectors;
          disks[i].prev_write_time = io_time;
                    
          break;
        }
      }
    }
  }
    
  fclose(fp);
  return 0;
}

// Physical interfaces have a device entry in sysfs; loopback, bridges, veth,
// macvlan and VPN interfaces don't.
int is_physical_interface(const char *name) {
  char path[PATH_MAX];

  snprintf(path, sizeof(path), "%s/%s/device", SYS_CLASS_NET, name);
  return access(path, F_OK) == 0;
}

// Read network statistics from /proc/net/dev
int read_network_stats(network_stats_t *network) {
  FILE *fp;
  char line[256];
  char interface[32];
  unsigned long long rx_bytes, rx_packets, rx_errs, rx_drop, rx_fifo, rx_frame, rx_compressed, rx_multicast;
  unsigned long long tx_bytes, tx_packets, tx_errs, tx_drop, tx_fifo, tx_colls, tx_carrier, tx_compressed;
    
  fp = fopen(PROC_NET_DEV, "r");
  if (!fp) {
    perror("Failed to open /proc/net/dev");
    return -1;
  }
    
  // Skip header lines
  fgets(line, sizeof(line), fp);
  fgets(line, sizeof(line), fp);
    
  network->is_active = 0;
    
  while (fgets(line, sizeof(line), fp)) {
    int parsed = sscanf(line, " %31[^:]: %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                        interface, &rx_bytes, &rx_packets, &rx_errs, &rx_drop, &rx_fifo, &rx_frame, &rx_compressed, &rx_multicast,
                        &tx_bytes, &tx_packets, &tx_errs, &tx_drop, &tx_fifo, &tx_colls, &tx_carrier, &tx_compressed);
        
    if (parsed >= 17) {
      interface_stats_t *stats = NULL;

      if (strcmp(interface, "lo") == 0 || !is_physical_interface(interface)) {
        continue;
      }

      for (int i = 0; i < network->num_interfaces; i++) {
        if (strcmp(network->interfaces[i].name, interface) == 0) {
          stats = &network->interfaces[i];
          break;
        }
      }

      if (!stats) {
        // New interface: record a baseline, there is nothing to compare yet
        if (network->num_interfaces == MAX_INTERFACES) {
          continue;
        }
        stats = &network->interfaces[network->num_interfaces++];
        strcpy(stats->name, interface);
      } else if (rx_bytes != stats->prev_rx_bytes || tx_bytes != stats->prev_tx_bytes) {
        network->is_active = 1;
        strcpy(network->active_name, interface);
      }

      stats->prev_rx_bytes = rx_bytes;
      stats->prev_tx_bytes = tx_bytes;
    }
  }
    
  fclose(fp);
  return 0;
}

// Update disk LEDs based on utilization
void update_disk_leds(disk_stats_t *disks, int num_disks) {
  for (int i = 0; i < num_disks; i++) {
    led_t *led = find_led(disks[i].device_name);

    if (!led) {
      continue;  // Unknown disk
    }

    // Red for high utilization, white for any other activity
    if (!disks[i].is_active) {
      set_led(led, LED_OFF);
    } else if (disks[i].utilization_percent >= HIGH_UTILIZATION_THRESHOLD) {
      set_led(led, LED_RED);
    } else {
      set_led(led, LED_WHITE);
    }

    if (debug) {
      printf("Disk %s: %.1f%% utilization, %s\n", 
             disks[i].device_name, 
             disks[i].utilization_percent,
             disks[i].is_active ? "active" : "idle");
    }
  }
}

// Update network LED based on activity
void update_network_led(network_stats_t *network) {
  set_led(find_led("network"), network->is_active ? LED_WHITE : LED_OFF);

  if (debug) {
    if (network->is_active) {
      printf("Network: active on %s\n", network->active_name);
    } else {
      printf("Network: idle\n");
    }
  }
}

int main(int argc, char *argv[]) {
  disk_stats_t disks[NUM_DISKS] = {
    {"sda", 0, 0, 0, 0, 0.0, 0},
    {"sdb", 0, 0, 0, 0, 0.0, 0},
    {"nvme0n1", 0, 0, 0, 0, 0.0, 0},
    {"nvme1n1", 0, 0, 0, 0, 0.0, 0},
    {"nvme2n1", 0, 0, 0, 0, 0.0, 0},
    {"nvme3n1", 0, 0, 0, 0, 0.0, 0}
  };
    
  network_stats_t network = {0};
  double last_sample, now;

  debug = getenv("LEDS_DEBUG") && strcmp(getenv("LEDS_DEBUG"), "true") == 0;
  
  // Set up signal handlers
  signal(SIGINT, signal_handler);
  signal(SIGTERM, signal_handler);

  if (debug) {
    printf("LED Disk & Network Activity Monitor\n");
    printf("Press Ctrl+C to exit\n\n");
  }
    
  // Initialize I2C
  if (init_i2c() < 0) {
    fprintf(stderr, "Failed to initialize I2C\n");
    return 1;
  }
    
  // Take over from the controller's own blinking, then turn off all LEDs
  disable_blinking();
  turn_off_all_leds();
    
  // Initialize disk stats (first read to establish baseline)
  last_sample = now_us();
  read_disk_stats(disks, NUM_DISKS, ACTIVITY_SAMPLE_INTERVAL);
  read_network_stats(&network);

  if (debug) printf("Starting monitoring loop...\n\n");
    
  // Main monitoring loop
  while (running) {
    usleep(ACTIVITY_SAMPLE_INTERVAL);
    if (!running) {
      break;
    }

    // Read current stats. LED commands add to the time between samples, so
    // measure it rather than assuming ACTIVITY_SAMPLE_INTERVAL.
    now = now_us();
    if (read_disk_stats(disks, NUM_DISKS, now - last_sample) < 0) {
      fprintf(stderr, "Failed to read disk stats\n");
      continue;
    }
    last_sample = now;
        
    if (read_network_stats(&network) < 0) {
      fprintf(stderr, "Failed to read network stats\n");
      continue;
    }
        
    // Update LEDs
    update_disk_leds(disks, NUM_DISKS);
    update_network_led(&network);
        
    if (debug) printf("---\n");
  }
    
  // Cleanup
  turn_off_all_leds();
  cleanup_i2c();
    
  if (debug) printf("LED monitor stopped.\n");
  return 0;
}
