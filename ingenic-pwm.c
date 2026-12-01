#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <getopt.h>
#include "version.h"

// Constants defining the number of PWM channels and their respective IOCTL commands
#define PWM_NUM          8
#define PWM_QUERY_STATUS 0x200
#define PWM_CONFIG       0x001
#define PWM_CONFIG_DUTY  0x002
#define PWM_ENABLE       0x010
#define PWM_DISABLE      0x100

// Structure representing the PWM configuration
struct pwm_ioctl_t {
    int index;     // PWM channel index
    int duty;      // PWM duty cycle in nanoseconds
    int period;    // PWM period in nanoseconds
    int polarity;  // PWM polarity (0: Inversed, 1: Normal)
    int enabled;   // Flag indicating if PWM is enabled or not
};

/*
 * Two kernel interfaces, one command line. The vendor modules give /dev/pwm
 * and the ioctls above. A kernel with an in-tree driver has the standard PWM
 * class in sysfs instead; fd is -1 there and chip holds the pwmchip directory.
 * Channel numbers are the same on both: the chip's line n is PWM channel n.
 */
#define SYSFS_PWM "/sys/class/pwm"

static int fd = -1;
static char chip[64];

static int sysfs_read(int channel, const char *attr, char *buf, size_t len) {
    char path[128];
    snprintf(path, sizeof(path), "%s/pwm%d/%s", chip, channel, attr);
    int f = open(path, O_RDONLY);
    if (f < 0)
        return -1;
    ssize_t n = read(f, buf, len - 1);
    close(f);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    buf[strcspn(buf, "\n")] = '\0';
    return 0;
}

static long sysfs_read_long(int channel, const char *attr) {
    char buf[32];
    return sysfs_read(channel, attr, buf, sizeof(buf)) ? -1 : atol(buf);
}

static int sysfs_write_path(const char *path, const char *val) {
    int f = open(path, O_WRONLY);
    if (f < 0)
        return -1;
    ssize_t n = write(f, val, strlen(val));
    int err = errno;
    close(f);
    errno = err;
    return n < 0 ? -1 : 0;
}

static int sysfs_write(int channel, const char *attr, const char *val) {
    char path[128];
    snprintf(path, sizeof(path), "%s/pwm%d/%s", chip, channel, attr);
    if (sysfs_write_path(path, val)) {
        fprintf(stderr, "Error setting PWM %s to %s: %s\n", attr, val, strerror(errno));
        return -1;
    }
    return 0;
}

static int sysfs_write_long(int channel, const char *attr, long val) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%ld", val);
    return sysfs_write(channel, attr, buf);
}

// The SoC's own chip, or the only one there is
static int sysfs_find_chip(void) {
    DIR *dir = opendir(SYSFS_PWM);
    struct dirent *de;
    char path[128], buf[256];

    if (!dir)
        return -1;
    chip[0] = '\0';
    while ((de = readdir(dir))) {
        if (strncmp(de->d_name, "pwmchip", 7))
            continue;
        snprintf(path, sizeof(path), SYSFS_PWM "/%.20s/device/of_node/compatible", de->d_name);
        int f = open(path, O_RDONLY);
        ssize_t n = f < 0 ? 0 : read(f, buf, sizeof(buf) - 1);
        if (f >= 0)
            close(f);
        buf[n > 0 ? n : 0] = '\0';
        int soc = !strncmp(buf, "ingenic,", 8);
        if (soc || !chip[0])
            snprintf(chip, sizeof(chip), SYSFS_PWM "/%.20s", de->d_name);
        if (soc)
            break;
    }
    closedir(dir);
    return chip[0] ? 0 : -1;
}

// A channel stays exported: the kernel stops it when it is released
static int sysfs_export(int channel) {
    char path[128], num[16];
    snprintf(path, sizeof(path), "%s/pwm%d", chip, channel);
    if (!access(path, F_OK))
        return 0;
    snprintf(path, sizeof(path), "%s/export", chip);
    snprintf(num, sizeof(num), "%d", channel);
    if (sysfs_write_path(path, num)) {
        fprintf(stderr, "Error claiming PWM channel %d: %s\n", channel, strerror(errno));
        return -1;
    }
    return 0;
}

static int pwm_open(int channel) {
    fd = open("/dev/pwm", O_RDWR);
    if (fd >= 0)
        return 0;
    if (sysfs_find_chip()) {
        perror("Error opening /dev/pwm, make sure pwm drivers are enabled");
        return -1;
    }
    return sysfs_export(channel);
}

static int pwm_set_period(struct pwm_ioctl_t *pwm) {
    if (fd >= 0)
        return ioctl(fd, PWM_CONFIG, pwm);
    // every write restarts a running channel: leave what is already set
    if (sysfs_read_long(pwm->index, "period") == pwm->period)
        return 0;
    // sysfs refuses a period below the duty it holds
    if (sysfs_read_long(pwm->index, "duty_cycle") > pwm->period &&
        sysfs_write_long(pwm->index, "duty_cycle", 0))
        return -1;
    return sysfs_write_long(pwm->index, "period", pwm->period);
}

static int pwm_set_duty(struct pwm_ioctl_t *pwm) {
    if (fd >= 0)
        return ioctl(fd, PWM_CONFIG_DUTY, pwm);
    if (sysfs_read_long(pwm->index, "duty_cycle") == pwm->duty)
        return 0;
    return sysfs_write_long(pwm->index, "duty_cycle", pwm->duty);
}

static int pwm_set_polarity(struct pwm_ioctl_t *pwm) {
    if (fd >= 0)
        return ioctl(fd, PWM_CONFIG, pwm);
    const char *pol = pwm->polarity ? "normal" : "inversed";
    char cur[16];
    if (!sysfs_read(pwm->index, "polarity", cur, sizeof(cur)) && !strcmp(cur, pol))
        return 0;
    // older kernels only change the polarity of a stopped channel
    long on = sysfs_read_long(pwm->index, "enable");
    if (on > 0 && sysfs_write(pwm->index, "enable", "0"))
        return -1;
    int ret = sysfs_write(pwm->index, "polarity", pol);
    if (on > 0 && sysfs_write(pwm->index, "enable", "1"))
        return -1;
    return ret;
}

static int pwm_set_enable(int channel, int on) {
    if (fd >= 0)
        return ioctl(fd, on ? PWM_ENABLE : PWM_DISABLE, channel);
    return sysfs_write(channel, "enable", on ? "1" : "0");
}

static int pwm_get_status(struct pwm_ioctl_t *pwm) {
    char pol[16];
    if (fd >= 0)
        return ioctl(fd, PWM_QUERY_STATUS, pwm);
    if (sysfs_read(pwm->index, "polarity", pol, sizeof(pol)))
        return -1;
    pwm->polarity = !strcmp(pol, "normal");
    pwm->enabled = sysfs_read_long(pwm->index, "enable") > 0;
    pwm->duty = sysfs_read_long(pwm->index, "duty_cycle");
    pwm->period = sysfs_read_long(pwm->index, "period");
    return 0;
}

// Function to display the usage information for the program
void print_usage(const char *prog_name) {
    printf("INGENIC PWM Control Version: %s\n", VERSION);
    printf("Usage: %s [options]\n\n", prog_name);
    printf("Options:\n");
    printf("  -c, --channel=<0-%d>            Specify PWM channel number\n", PWM_NUM-1);
    printf("  -q, --query                    Query channel state\n");
    printf("  -e, --enable                   Enable channel\n");
    printf("  -d, --disable                  Disable channel\n");
    printf("  -p, --polarity=<0|1>           Set polarity (0: Inversed, 1: Normal)\n");
    printf("  -D, --duty=<duty_ns>           Set duty cycle in ns\n");
    printf("  -P, --period=<period_ns>       Set period in ns\n");
    printf("  -r, --ramp=<value>             Ramp PWM (+value: Ramp up, -value: Ramp down)\n");
    printf("  -x, --max_duty=<max_duty_ns>   Set max duty for ramping\n");
    printf("  -n, --min_duty=<min_duty_ns>   Set min duty for ramping\n");
    printf("  -h, --help                     Display this help message\n");
}

// Function to query and display the current status of a given PWM channel
int query_pwm_status(int channel) {
    struct pwm_ioctl_t pwm_status;
    pwm_status.index = channel;
    if (pwm_get_status(&pwm_status) != -1) {
        printf("PWM Channel %d Status:\n", channel);
        printf("Enabled: %s\n", pwm_status.enabled ? "Enabled" : "Disabled");
        printf("Polarity: %s\n", pwm_status.polarity ? "Normal" : "Inversed");
        printf("Duty: %d ns\n", pwm_status.duty);
        printf("Period: %d ns\n", pwm_status.period);
        return 0;
    }
    perror("Error querying PWM status");
    return -1;
}

// Function to ramp up or down the PWM duty cycle based on provided parameters
void ramp_pwm(int channel, int ramp_value, int max_duty, int min_duty, int period_ns) {
    int duty;
    struct pwm_ioctl_t pwm_data;
    pwm_data.index = channel;
    pwm_data.period = period_ns;  // Set the period

    if (ramp_value > 0) {  // Ramp up
        for (duty = min_duty; duty <= max_duty; duty += abs(ramp_value)) {
            pwm_data.duty = duty;
            pwm_set_duty(&pwm_data);
            usleep(50000);  // Introduce a 50 ms delay between each change
        }
    } else if (ramp_value < 0) {  // Ramp down
        for (duty = max_duty; duty >= min_duty; duty -= abs(ramp_value)) {
            pwm_data.duty = duty;
            pwm_set_duty(&pwm_data);
            usleep(50000);  // Introduce a 50 ms delay between each change
        }
    }
}

int main(int argc, char *argv[]) {
    // Initialize default values for the variables representing command-line options
    int channel = -1;
    int polarity = -1;
    int duty_ns = -1;
    int period_ns = -1;
    int enable = 0;
    int disable = 0;
    int query = 0;
    int ramp_value = 0;  // 0 means no ramping. Positive means ramp up, negative means ramp down.
    int max_duty = -1;
    int min_duty = -1;

    // Define the long-format options for the command-line arguments
    struct option long_options[] = {
        {"channel", required_argument, NULL, 'c'},
        {"query", no_argument, NULL, 'q'},
        {"enable", no_argument, NULL, 'e'},
        {"disable", no_argument, NULL, 'd'},
        {"polarity", required_argument, NULL, 'p'},
        {"duty", required_argument, NULL, 'D'},
        {"period", required_argument, NULL, 'P'},
        {"ramp", required_argument, NULL, 'r'},
        {"max_duty", required_argument, NULL, 'x'},
        {"min_duty", required_argument, NULL, 'n'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };

    // Display usage information if no arguments are provided
    if (argc == 1) {
        print_usage(argv[0]);
        return 0;
    }

    // Parse the command-line arguments
    int opt;
    while ((opt = getopt_long(argc, argv, "c:qedp:D:P:r:x:n:h", long_options, NULL)) != -1) {
        switch (opt) {
            case 'c':
                channel = atoi(optarg);
                break;
            case 'q':
                query = 1;
                break;
            case 'e':
                enable = 1;
                break;
            case 'd':
                disable = 1;
                break;
            case 'p':
                polarity = atoi(optarg);
                break;
            case 'D':
                duty_ns = atoi(optarg);
                break;
            case 'P':
                period_ns = atoi(optarg);
                break;
            case 'r':
                ramp_value = atoi(optarg);
                break;
            case 'x':
                max_duty = atoi(optarg);
                break;
            case 'n':
                min_duty = atoi(optarg);
                break;
            case 'h':
                print_usage(argv[0]);
                return 0;
            default:
                print_usage(argv[0]);
                return -1;
        }
    }

    // Validate the provided PWM channel number
    if (channel < 0 || channel >= PWM_NUM) {
        printf("Error: Invalid PWM channel number.\n");
        return -1;
    }

    // Open the PWM device for reading and writing
    if (pwm_open(channel))
        return -1;

    // Only the standard interface reports what the kernel refused
    int ret = 0;

    // Structure to hold the PWM configuration for the ioctl calls
    struct pwm_ioctl_t pwm_data = {0};  // Initialize to zero
    pwm_data.index = channel;

    // Set the PWM period if provided
    if (period_ns != -1) {
        pwm_data.period = period_ns;
        ret |= pwm_set_period(&pwm_data);
    }

    // Set the PWM duty cycle if provided
    if (duty_ns != -1) {
        pwm_data.duty = duty_ns;
        ret |= pwm_set_duty(&pwm_data);
    }

    // Set the PWM polarity if provided
    if (polarity != -1) {
        pwm_data.polarity = polarity;
        ret |= pwm_set_polarity(&pwm_data);
    }

    // Enable the PWM channel if the 'enable' flag is set
    if (enable) {
        ret |= pwm_set_enable(channel, 1);
    }

    // Disable the PWM channel if the 'disable' flag is set
    if (disable) {
        ret |= pwm_set_enable(channel, 0);
    }

    // Query the PWM status if the 'query' flag is set
    if (query) {
        ret |= query_pwm_status(channel);
    }

    // Ramp the PWM duty cycle if the 'ramp_value' is not zero
    if (ramp_value) {
        if (period_ns != -1) {
            ramp_pwm(channel, ramp_value, max_duty, min_duty, period_ns);
        } else {
            printf("Error: A valid period must be specified for ramping.\n");
            if (fd >= 0)
                close(fd);
            return -1;
        }
    }

    if (fd < 0)
        return ret ? 1 : 0;

    // Close the PWM device file descriptor
    close(fd);
    return 0;
}
