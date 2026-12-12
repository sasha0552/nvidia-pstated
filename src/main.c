#include <nvapi.h>
#include <nvml.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>

#ifdef _WIN32
  #include <windows.h>
#elif __linux__
  #include <unistd.h>
#endif

#include "nvapi.h"
#include "nvml.h"
#include "utils.h"

/***** ***** ***** ***** ***** CONSTANTS ***** ***** ***** ***** *****/

// Graphics clock (in MHz) for the high performance state in clock mode (0 = default clocks)
#define CLOCK_GPU_HIGH 0

// Graphics clock (in MHz) for the low performance state in clock mode (0 = lowest supported clock)
#define CLOCK_GPU_LOW 0

// Memory clock (in MHz) for the high performance state in clock mode (0 = unmanaged on Volta and newer)
#define CLOCK_MEM_HIGH 0

// Memory clock (in MHz) for the low performance state in clock mode (0 = unmanaged on Volta and newer)
#define CLOCK_MEM_LOW 0

// Number of iterations to wait before considering disabling the fan
#define ITERATIONS_BEFORE_IDLE 9000

// Number of iterations to wait before invoking the keepalive fan script
#define ITERATIONS_BEFORE_KEEPALIVE 10

// Number of iterations to wait before switching states
#define ITERATIONS_BEFORE_SWITCH 30

// High performance state for the GPU
#define PERFORMANCE_STATE_HIGH 16

// Low performance state for the GPU
#define PERFORMANCE_STATE_LOW 8

// Sleep interval (in milliseconds) between utilization checks
#define SLEEP_INTERVAL 100

// Temperature threshold (in degrees C)
#define TEMPERATURE_THRESHOLD 80

// Utilization threshold (in percentage)
#define UTILIZATION_THRESHOLD 0

/***** ***** ***** ***** ***** STRUCTURES ***** ***** ***** ***** *****/

// Structure to hold the state of each GPU
typedef struct {
  // Counter for iterations when in a specific state
  unsigned int iterations;

  // Current performance state of the GPU
  unsigned int pstateId;

  // GPU management state
  bool managed;

  // Flag to prevent idle ticks
  bool preventIdleTick;

  // Lowest graphics clock (in MHz) supported by the GPU
  unsigned int lowestGpuClock;

  // Lowest memory clock (in MHz) supported by the GPU
  unsigned int lowestMemClock;

  // Flag indicating whether the GPU is older than Volta, and can only use applications clocks
  bool useApplicationsClocks;
} gpuState;

/***** ***** ***** ***** ***** VARIABLES ***** ***** ***** ***** *****/

// Flag indicating whether the program should continue running
static volatile sig_atomic_t shouldRun = true;

// Flag indicating whether an error has occurred
static bool errorOccurred = false;

// Flags to check initialization status of NVML and NVAPI libraries
static bool nvapiInitialized = false;
static bool nvmlInitialized = false;

// Variables to store device handles for all GPUs
static NvPhysicalGpuHandle nvapiDevices[NVAPI_MAX_PHYSICAL_GPUS];
static nvmlDevice_t nvmlDevices[NVAPI_MAX_PHYSICAL_GPUS];

// Variable to store the number of GPU devices
static unsigned int deviceCount;

// Variable to store GPU temperature
static unsigned int temperature;

// Variable to store GPU utilization information
static nvmlUtilization_t utilization;

// Variable to store GPU states
static gpuState gpuStates[NVAPI_MAX_PHYSICAL_GPUS];

// Variable to store fan state
static int fanEnabled = 0;

// Variable to store idle time
static unsigned int idleTime = 0;

// Variable to store keepalive iterations
static unsigned int keepaliveIterations = 0;

// Flag indicating whether clock control is used instead of performance states
static bool clockMode = false;

// Flag indicating whether memory clocks are managed in clock mode
static bool manageMemoryClocks = false;

// Flag indicating whether the clocks may have been changed and have to be restored on exit
static bool clocksChanged = false;

// Variables to store the clocks used in clock mode
static unsigned long clockGpuHigh = CLOCK_GPU_HIGH;
static unsigned long clockGpuLow = CLOCK_GPU_LOW;
static unsigned long clockMemHigh = CLOCK_MEM_HIGH;
static unsigned long clockMemLow = CLOCK_MEM_LOW;

/***** ***** ***** ***** ***** FUNCTIONS ***** ***** ***** ***** *****/

static void handle_exit(int signal) {
  // Check if the received signal is SIGINT or SIGTERM
  if (signal == SIGINT || signal == SIGTERM) {
    // Set the global flag to false to indicate the program should stop running
    shouldRun = false;
  }
}

static bool invoke_fan_script(bool isEnableScript, char * script) {
  // If the fan state is already as desired
  if (fanEnabled == (isEnableScript ? 1 : 2)) {
    // Skip invoking the script
    return true;
  }

  // If script is provided
  if (script != NULL) {
    // Print message indicating the script is being invoked
    printf("Invoking fan %s script\n", isEnableScript ? "enable" : "disable");

    // Execute the fan enable script
    int ret = system(script);

    // Check if the script execution was successful
    if (ret != 0) {
      // Print error message if the script failed
      printf("Fan %s script failed with exit code %d\n", isEnableScript ? "enable" : "disable", ret);

      // It would be better to continue running even if the script fails
      //return false;
    }
  }

  // Update the fan state
  fanEnabled = isEnableScript ? 1 : 2;

  // Return true to indicate success
  return true;
}

static bool enter_pstate(unsigned int i, unsigned int pstateId) {
  // Get the current state of the GPU
  gpuState * state = &gpuStates[i];

  // If GPU are unmanaged
  if (!state->managed) {
    // Return true to indicate success
    return true;
  }

  // Set the GPU to the desired performance state
  NVAPI_CALL(NvAPI_GPU_SetForcePstate(nvapiDevices[i], pstateId, 0), failure);

  // Reset the iteration counter
  state->iterations = 0;

  // Update the GPU state with the new performance state
  state->pstateId = pstateId;

  // Print the current GPU state
  printf("GPU %u entered performance state %u\n", i, state->pstateId);

  // Return true to indicate success
  return true;

  failure:
  // Return false to indicate failure
  return false;
}

static bool get_lowest_clocks(unsigned int i) {
  // Variable to hold the list of supported clocks
  unsigned int * clocks = NULL;

  // Get the current state of the GPU
  gpuState * state = &gpuStates[i];

  // If GPU are unmanaged
  if (!state->managed) {
    // Return true to indicate success
    return true;
  }

  /***** MEMORY CLOCK *****/
  {
    // NVML does not provide a constant for the number of supported clocks, so probe with a
    // single element buffer to let NVML report how many elements it actually needs
    unsigned int probe[1];
    unsigned int count = 1;

    // Get the number of supported memory clocks
    NVML_CALL_QUERY_SIZE(nvmlDeviceGetSupportedMemoryClocks(nvmlDevices[i], &count, probe), failure);

    // If the GPU does not report any memory clock
    if (count == 0) {
      // Print the error message to standard error
      fprintf(stderr, "GPU %u does not report any supported memory clock\n", i);

      // Jump to the failure handling code
      goto failure;
    }

    // Allocate the list of supported memory clocks
    SAFE_MALLOC(clocks, count * sizeof(*clocks), failure);

    // Get the supported memory clocks
    NVML_CALL(nvmlDeviceGetSupportedMemoryClocks(nvmlDevices[i], &count, clocks), failure);

    // Assume the first clock is the lowest one
    state->lowestMemClock = clocks[0];

    // Look for a lower clock in the remaining ones
    for (unsigned int j = 1; j < count; j++) {
      if (clocks[j] < state->lowestMemClock) {
        state->lowestMemClock = clocks[j];
      }
    }

    // Free the list of supported memory clocks
    SAFE_FREE(clocks);
  }

  /***** GRAPHICS CLOCK *****/
  {
    // NVML reports the supported graphics clocks for a given memory clock, so query the ones
    // available at the lowest memory clock, which is the lowest operating point of the GPU
    unsigned int probe[1];
    unsigned int count = 1;

    // Get the number of supported graphics clocks
    NVML_CALL_QUERY_SIZE(nvmlDeviceGetSupportedGraphicsClocks(nvmlDevices[i], state->lowestMemClock, &count, probe), failure);

    // If the GPU does not report any graphics clock
    if (count == 0) {
      // Print the error message to standard error
      fprintf(stderr, "GPU %u does not report any supported graphics clock\n", i);

      // Jump to the failure handling code
      goto failure;
    }

    // Allocate the list of supported graphics clocks
    SAFE_MALLOC(clocks, count * sizeof(*clocks), failure);

    // Get the supported graphics clocks
    NVML_CALL(nvmlDeviceGetSupportedGraphicsClocks(nvmlDevices[i], state->lowestMemClock, &count, clocks), failure);

    // Assume the first clock is the lowest one
    state->lowestGpuClock = clocks[0];

    // Look for a lower clock in the remaining ones
    for (unsigned int j = 1; j < count; j++) {
      if (clocks[j] < state->lowestGpuClock) {
        state->lowestGpuClock = clocks[j];
      }
    }

    // Free the list of supported graphics clocks
    SAFE_FREE(clocks);
  }

  // Print the lowest clocks of the GPU
  printf("GPU %u lowest clocks: %u MHz (graphics), %u MHz (memory)\n", i, state->lowestGpuClock, state->lowestMemClock);

  // Return true to indicate success
  return true;

  failure:
  // Free the list of supported clocks
  SAFE_FREE(clocks);

  // Return false to indicate failure
  return false;
}

static bool apply_clocks(unsigned int i, unsigned int gpuClock, unsigned int memClock) {
  #if NVML_API_VERSION < 14
    // Get the current state of the GPU
    gpuState * state = &gpuStates[i];

    // If the GPU is older than Volta, and can only use applications clocks
    if (state->useApplicationsClocks) {
      // Applications clocks set both domains in a single call, so a clock is only locked when both
      // domains are requested, and the default clocks are otherwise restored for both at once
      if (gpuClock == 0 || memClock == 0) {
        // Restore the default clocks of the GPU
        NVML_CALL(nvmlDeviceResetApplicationsClocks(nvmlDevices[i]), failure);
      } else {
        // Set the clocks of the GPU
        NVML_CALL(nvmlDeviceSetApplicationsClocks(nvmlDevices[i], memClock, gpuClock), failure);
      }

      // Return true to indicate success
      return true;
    }
  #endif

  // If a graphics clock is requested
  if (gpuClock != 0) {
    // Lock the graphics clock of the GPU to it
    NVML_CALL(nvmlDeviceSetGpuLockedClocks(nvmlDevices[i], gpuClock, gpuClock), failure);
  } else {
    // Otherwise, restore the default graphics clock of the GPU
    NVML_CALL(nvmlDeviceResetGpuLockedClocks(nvmlDevices[i]), failure);
  }

  // If memory clocks are managed
  if (manageMemoryClocks) {
    // If a memory clock is requested
    if (memClock != 0) {
      // Lock the memory clock of the GPU to it
      NVML_CALL(nvmlDeviceSetMemoryLockedClocks(nvmlDevices[i], memClock, memClock), failure);
    } else {
      // Otherwise, restore the default memory clock of the GPU
      NVML_CALL(nvmlDeviceResetMemoryLockedClocks(nvmlDevices[i]), failure);
    }
  }

  // Return true to indicate success
  return true;

  failure:
  // Return false to indicate failure
  return false;
}

static bool enter_clockstate(unsigned int i, unsigned int pstateId, bool highPerformance) {
  // Get the current state of the GPU
  gpuState * state = &gpuStates[i];

  // If GPU are unmanaged
  if (!state->managed) {
    // Return true to indicate success
    return true;
  }

  // Variables to hold the clocks to use
  unsigned int gpuClock;
  unsigned int memClock;

  // If the GPU should enter the high performance state
  if (highPerformance) {
    // Use the configured high performance clocks
    gpuClock = (unsigned int) clockGpuHigh;
    memClock = (unsigned int) clockMemHigh;
  } else {
    // Use the configured low performance graphics clock, or the lowest supported one
    gpuClock = clockGpuLow != 0 ? (unsigned int) clockGpuLow : state->lowestGpuClock;

    // Use the configured low performance memory clock. Applications clocks set both domains at
    // once, so they fall back to the lowest supported memory clock, while locked clocks keep the
    // memory clock unmanaged when it is not configured
    memClock = clockMemLow != 0 ? (unsigned int) clockMemLow : (state->useApplicationsClocks ? state->lowestMemClock : 0);
  }

  // Set the clocks of the GPU
  if (!apply_clocks(i, gpuClock, memClock)) {
    // Return false to indicate failure
    return false;
  }

  // Reset the iteration counter
  state->iterations = 0;

  // Update the GPU state with the new performance state
  state->pstateId = pstateId;

  // Print the current GPU state
  if (gpuClock != 0) {
    printf("GPU %u entered clock state %u MHz\n", i, gpuClock);
  } else {
    printf("GPU %u entered clock state default\n", i);
  }

  // Return true to indicate success
  return true;
}

static bool reset_clockstate(unsigned int i) {
  // Get the current state of the GPU
  gpuState * state = &gpuStates[i];

  // If GPU are unmanaged
  if (!state->managed) {
    // Return true to indicate success
    return true;
  }

  // Restore the default clocks of the GPU
  if (!apply_clocks(i, 0, 0)) {
    // Return false to indicate failure
    return false;
  }

  // Print the current GPU state
  printf("GPU %u clocks restored to default\n", i);

  // Return true to indicate success
  return true;
}

static bool enter_state(unsigned int i, unsigned int pstateId, bool highPerformance) {
  // If clock control is used instead of performance states
  if (clockMode) {
    // Set the clocks of the GPU
    return enter_clockstate(i, pstateId, highPerformance);
  }

  // Set the performance state of the GPU
  if (!enter_pstate(i, pstateId)) {
    // Some GPUs (Tesla P100, V100, etc) expose a single performance state and always reject this
    // call, so point at clock mode instead of silently switching to it, as the call may also fail
    // because of an invalid performance state, a driver failure, or any other unrelated reason
    fprintf(stderr, "If GPU %u does not support performance states, restart the daemon with --clock-mode.\n", i);

    // Return false to indicate failure
    return false;
  }

  // Return true to indicate success
  return true;
}

static int run(int argc, char * argv[]) {
  /***** OPTIONS *****/
  char * disableFanScript = NULL;
  char * enableFanScript = NULL;
  char * keepaliveFanScript = NULL;
  unsigned long ids[NVAPI_MAX_PHYSICAL_GPUS] = { 0 };
  size_t idsCount = 0;
  unsigned long iterationsBeforeIdle = ITERATIONS_BEFORE_IDLE;
  unsigned long iterationsBeforeKeepalive = ITERATIONS_BEFORE_KEEPALIVE;
  unsigned long iterationsBeforeSwitch = ITERATIONS_BEFORE_SWITCH;
  unsigned long performanceStateHigh = PERFORMANCE_STATE_HIGH;
  unsigned long performanceStateLow = PERFORMANCE_STATE_LOW;
  unsigned long sleepInterval = SLEEP_INTERVAL;
  unsigned long temperatureThreshold = TEMPERATURE_THRESHOLD;
  unsigned long utilizationThreshold = UTILIZATION_THRESHOLD;

  /***** OPTION PARSING *****/
  {
    // Iterate through command-line arguments
    for (unsigned int i = 1; i < argc; i++) {
      // Check if the option is "-i" or "--ids" and if there is a next argument
      if ((IS_OPTION("-i") || IS_OPTION("--ids")) && HAS_NEXT_ARG) {
        // Parse the integer array option and store it in ids
        ASSERT_TRUE(parse_ulong_array(argv[++i], ",", NVAPI_MAX_PHYSICAL_GPUS, ids, &idsCount), usage);
      }

      // Check if the option is "-h" or "--help"
      if ((IS_OPTION("-h") || IS_OPTION("--help"))) {
        // Print usage instructions
        goto usage;
      }

      // Check if the option is "-c" or "--clock-mode"
      if ((IS_OPTION("-c") || IS_OPTION("--clock-mode"))) {
        // Use clock control instead of performance states
        clockMode = true;
      }

      // Check if the option is "-cgh" or "--clock-gpu-high" and if there is a next argument
      if ((IS_OPTION("-cgh") || IS_OPTION("--clock-gpu-high")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in clockGpuHigh
        ASSERT_TRUE(parse_ulong(argv[++i], &clockGpuHigh), usage);

        // Reject clocks that do not fit in the type used by NVML
        ASSERT_TRUE(clockGpuHigh <= UINT_MAX, usage);
      }

      // Check if the option is "-cgl" or "--clock-gpu-low" and if there is a next argument
      if ((IS_OPTION("-cgl") || IS_OPTION("--clock-gpu-low")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in clockGpuLow
        ASSERT_TRUE(parse_ulong(argv[++i], &clockGpuLow), usage);

        // Reject clocks that do not fit in the type used by NVML
        ASSERT_TRUE(clockGpuLow <= UINT_MAX, usage);
      }

      // Check if the option is "-cmh" or "--clock-mem-high" and if there is a next argument
      if ((IS_OPTION("-cmh") || IS_OPTION("--clock-mem-high")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in clockMemHigh
        ASSERT_TRUE(parse_ulong(argv[++i], &clockMemHigh), usage);

        // Reject clocks that do not fit in the type used by NVML
        ASSERT_TRUE(clockMemHigh <= UINT_MAX, usage);
      }

      // Check if the option is "-cml" or "--clock-mem-low" and if there is a next argument
      if ((IS_OPTION("-cml") || IS_OPTION("--clock-mem-low")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in clockMemLow
        ASSERT_TRUE(parse_ulong(argv[++i], &clockMemLow), usage);

        // Reject clocks that do not fit in the type used by NVML
        ASSERT_TRUE(clockMemLow <= UINT_MAX, usage);
      }

      // Check if the option is "-dfs" or "("--disable-fan-script" and if there is a next argument
      if ((IS_OPTION("-dfs") || IS_OPTION("--disable-fan-script")) && HAS_NEXT_ARG) {
        // Store it in disableFanScript
        disableFanScript = argv[++i];
      }

      // Check if the option is "-efs" or --enable-fan-script" and if there is a next argument
      if ((IS_OPTION("-efs") || IS_OPTION("--enable-fan-script")) && HAS_NEXT_ARG) {
        // Store it in enableFanScript
        enableFanScript = argv[++i];
      }

      // Check if the option is "-ibi" or "--iterations-before-idle" and if there is a next argument
      if ((IS_OPTION("-ibi") || IS_OPTION("--iterations-before-idle")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in iterationsBeforeIdle
        ASSERT_TRUE(parse_ulong(argv[++i], &iterationsBeforeIdle), usage);
      }

      // Check if the option is "-ibk" or "--iterations-before-keepalive" and if there is a next argument
      if ((IS_OPTION("-ibk") || IS_OPTION("--iterations-before-keepalive")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in iterationsBeforeKeepalive
        ASSERT_TRUE(parse_ulong(argv[++i], &iterationsBeforeKeepalive), usage);
      }

      // Check if the option is "-ibs" or "--iterations-before-switch" and if there is a next argument
      if ((IS_OPTION("-ibs") || IS_OPTION("--iterations-before-switch")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in iterationsBeforeSwitch
        ASSERT_TRUE(parse_ulong(argv[++i], &iterationsBeforeSwitch), usage);
      }

      // Check if the option is "-kfs" or --keepalive-fan-script" and if there is a next argument
      if ((IS_OPTION("-kfs") || IS_OPTION("--keepalive-fan-script")) && HAS_NEXT_ARG) {
        // Store it in keepaliveFanScript
        keepaliveFanScript = argv[++i];
      }

      // Check if the option is "-psh" or "--performance-state-high" and if there is a next argument
      if ((IS_OPTION("-psh") || IS_OPTION("--performance-state-high")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in performanceStateHigh
        ASSERT_TRUE(parse_ulong(argv[++i], &performanceStateHigh), usage);
      }

      // Check if the option is "-psl" or "--performance-state-low" and if there is a next argument
      if ((IS_OPTION("-psl") || IS_OPTION("--performance-state-low")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in performanceStateLow
        ASSERT_TRUE(parse_ulong(argv[++i], &performanceStateLow), usage);
      }

      // Check if the option is "-s" or "--service"
      if ((IS_OPTION("-s") || IS_OPTION("--service"))) {
        // Skip option
        continue;
      }

      // Check if the option is "-si" or "--sleep-interval" and if there is a next argument
      if ((IS_OPTION("-si") || IS_OPTION("--sleep-interval")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in sleepInterval
        ASSERT_TRUE(parse_ulong(argv[++i], &sleepInterval), usage);
      }

      // Check if the option is "-tt" or "--temperature-threshold" and if there is a next argument
      if ((IS_OPTION("-tt") || IS_OPTION("--temperature-threshold")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in temperatureThreshold
        ASSERT_TRUE(parse_ulong(argv[++i], &temperatureThreshold), usage);
      }

      // Check if the option is "-ut" or "--utilization-threshold" and if there is a next argument
      if ((IS_OPTION("-ut") || IS_OPTION("--utilization-threshold")) && HAS_NEXT_ARG) {
        // Parse the integer option and store it in utilizationThreshold
        ASSERT_TRUE(parse_ulong(argv[++i], &utilizationThreshold), usage);
      }
    }

    // Display usage instructions to the user
    if (false) {
      // Display usage instructions to the user
      usage:

      // Print the usage instructions
      printf("Usage: %s [options]\n", argv[0]);
      printf("\n");
      printf("Options:\n");
      printf("  -c, --clock-mode                            Control the GPU clocks instead of the performance states (default: disabled)\n");
      printf("  -cgh, --clock-gpu-high <value>              Set the high performance graphics clock in MHz, in clock mode (default: %u, the default clocks)\n", CLOCK_GPU_HIGH);
      printf("  -cgl, --clock-gpu-low <value>               Set the low performance graphics clock in MHz, in clock mode (default: %u, the lowest supported clock)\n", CLOCK_GPU_LOW);
      printf("  -cmh, --clock-mem-high <value>              Set the high performance memory clock in MHz, in clock mode (default: %u, unmanaged on Volta and newer)\n", CLOCK_MEM_HIGH);
      printf("  -cml, --clock-mem-low <value>               Set the low performance memory clock in MHz, in clock mode (default: %u, unmanaged on Volta and newer)\n", CLOCK_MEM_LOW);
      printf("  -dfs, --disable-fan-script <value>          Script to run when the GPU fan should be disabled (default: none)\n");
      printf("  -efs, --enable-fan-script <value>           Script to run when the GPU fan should be enabled (default: none)\n");
      printf("  -i, --ids <value><,value...>                Set the GPU(s) to control (default: all)\n");
      printf("  -ibi, --iterations-before-idle <value>      Set the number of iterations to wait before considering disabling the fan (default: %u)\n", ITERATIONS_BEFORE_IDLE);
      printf("  -ibk, --iterations-before-keepalive <value> Set the number of iterations to wait before executing keepalive script again (default: %u)\n", ITERATIONS_BEFORE_KEEPALIVE);
      printf("  -ibs, --iterations-before-switch <value>    Set the number of iterations to wait before switching states (default: %u)\n", ITERATIONS_BEFORE_SWITCH);
      printf("  -kfs, --keepalive-fan-script <value>        Script to run periodically, with the intended state of the fan (default: none)\n");
      printf("  -psh, --performance-state-high <value>      Set the high performance state for the GPU (default: %u)\n", PERFORMANCE_STATE_HIGH);
      printf("  -psl, --performance-state-low <value>       Set the low performance state for the GPU (default: %u)\n", PERFORMANCE_STATE_LOW);

      #ifdef _WIN32
        printf("  -s, --service                               Run as a Windows service\n");
      #endif

      printf("  -si, --sleep-interval <value>               Set the sleep interval in milliseconds between utilization checks (default: %u)\n", SLEEP_INTERVAL);
      printf("  -tt, --temperature-threshold <value>        Set the temperature threshold in degrees C (default: %u)\n", TEMPERATURE_THRESHOLD);
      printf("  -ut, --utilization-threshold <value>        Set the utilization threshold in percentage (default: %u)\n", UTILIZATION_THRESHOLD);

      // Jump to the error handling code
      goto errored;
    }
  }

  /***** SIGNALS *****/
  {
    // Set up signal handling
    signal(SIGINT, handle_exit);
    signal(SIGTERM, handle_exit);
  }

  /***** NVAPI INIT *****/
  {
    // Initialize NVAPI library
    NVAPI_CALL(NvAPI_Initialize(), errored);

    // Mark NVAPI as initialized
    nvapiInitialized = true;
  }

  /***** NVML INIT *****/
  {
    // Initialize NVML library
    NVML_CALL(nvmlInit(), errored);

    // Mark NVML as initialized
    nvmlInitialized = true;
  }

  /***** NVAPI HANDLES *****/
  {
    // Get NVAPI device handles for all GPUs
    NVAPI_CALL(NvAPI_EnumPhysicalGPUs(nvapiDevices, &deviceCount), errored);
  }

  /***** NVML HANDLES *****/
  {
    // Get NVML device handles for all GPUs
    for (unsigned int i = 0; i < deviceCount; i++) {
      NVML_CALL(nvmlDeviceGetHandleByIndex(i, &nvmlDevices[i]), errored);
    }
  }

  /***** SORT NVAPI HANDLES */
  {
    // Array to hold NVML device identifiers
    NvU32 nvmlIdentifiers[NVAPI_MAX_PHYSICAL_GPUS];

    // Array to hold NVAPI device identifiers
    NvU32 nvapiIdentifiers[NVAPI_MAX_PHYSICAL_GPUS];

    // Step 1: Loop through each device to retrieve and store NVML and NVAPI identifiers
    for (unsigned int i = 0; i < deviceCount; i++) {
      // Initialize struct to hold PCI info
      nvmlPciInfo_t nvmlPciInfo;

      // Get PCI info
      NVML_CALL(nvmlDeviceGetPciInfo(nvmlDevices[i], &nvmlPciInfo), errored);

      // Store bus and slot: GPUs can share a bus (e.g. passed through
      // to a VM), so the bus number alone does not identify one.
      nvmlIdentifiers[i] = (nvmlPciInfo.bus << 8) | nvmlPciInfo.device;

      // Variable to hold bus id
      NvU32 nvapiBusId;

      // Get bus id
      NVAPI_CALL(NvAPI_GPU_GetBusId(nvapiDevices[i], &nvapiBusId), errored);

      // Variable to hold slot id
      NvU32 nvapiSlotId;

      // Get slot id
      NVAPI_CALL(NvAPI_GPU_GetBusSlotId(nvapiDevices[i], &nvapiSlotId), errored);

      // Store bus and slot in nvapiIdentifiers array
      nvapiIdentifiers[i] = (nvapiBusId << 8) | nvapiSlotId;
    }

    // Array to store NVAPI device handles in sorted order
    NvPhysicalGpuHandle sortedNvapiDevices[NVAPI_MAX_PHYSICAL_GPUS];

    // Step 2: Match and order NVAPI devices based on serial numbers
    for (unsigned int i = 0; i < deviceCount; i++) {
      // Fall back to enumeration order if no identifier matches
      sortedNvapiDevices[i] = nvapiDevices[i];

      for (unsigned int j = 0; j < deviceCount; j++) {
        // Compare NVML and NVAPI identifiers
        if (nvmlIdentifiers[i] == nvapiIdentifiers[j]) {
          // Store matched device handle in sorted array
          sortedNvapiDevices[i] = nvapiDevices[j];

          // Exit the inner loop
          break;
        }
      }
    }

    // Step 3: Copy sorted handles back to original array
    memcpy(nvapiDevices, sortedNvapiDevices, sizeof(sortedNvapiDevices));
  }

  /***** INIT *****/
  {
    // Print ids
    {
      // Print the initial text
      printf("ids = ");

      // Loop through each element in the array
      for (size_t i = 0; i < idsCount; i++) {
        // Print the current element with %lu for unsigned long
        printf("%lu", ids[i]);

        // If this is not the last element
        if (i + 1 < idsCount) {
          // Print a comma
          printf(",");
        }
      }

      // If array is empty
      if (idsCount == 0) {
        // Print "N/A"
        printf("N/A");
      }

      // Print the count of elements in the array and newline character
      printf(" (%zu)\n", idsCount);
    }

    // Print remaining variables
    printf("clockGpuHigh = %lu\n", clockGpuHigh);
    printf("clockGpuLow = %lu\n", clockGpuLow);
    printf("clockMemHigh = %lu\n", clockMemHigh);
    printf("clockMemLow = %lu\n", clockMemLow);
    printf("clockMode = %s\n", clockMode ? "true" : "false");
    printf("disableFanScript = %s\n", disableFanScript ? disableFanScript : "N/A");
    printf("enableFanScript = %s\n", enableFanScript ? enableFanScript : "N/A");
    printf("iterationsBeforeIdle = %lu\n", iterationsBeforeIdle);
    printf("iterationsBeforeKeepalive = %lu\n", iterationsBeforeKeepalive);
    printf("iterationsBeforeSwitch = %lu\n", iterationsBeforeSwitch);
    printf("keepaliveFanScript = %s\n", keepaliveFanScript ? keepaliveFanScript : "N/A");
    printf("performanceStateHigh = %lu\n", performanceStateHigh);
    printf("performanceStateLow = %lu\n", performanceStateLow);
    printf("sleepInterval = %lu\n", sleepInterval);
    printf("temperatureThreshold = %lu\n", temperatureThreshold);
    printf("utilizationThreshold = %lu\n", utilizationThreshold);

    // Check if there are specific GPU ids to process
    if (idsCount != 0) {
      // Iterate over each provided id
      for (size_t i = 0; i < idsCount; i++) {
        // Get the current id
        unsigned long id = ids[i];

        // Validate the id
        if (id < 0 || id > deviceCount) {
          // Print error message for invalid id
          printf("Invalid GPU id: %zu\n", i);

          // Skip to the next id
          continue;
        }

        // Get the current state of the GPU
        gpuState * state = &gpuStates[id];

        // Mark the GPU as managed
        state->managed = true;
      }
    } else {
      // Iterate through each GPU
      for (unsigned int i = 0; i < deviceCount; i++) {
        // Get the current state of the GPU
        gpuState * state = &gpuStates[i];

        // Mark the GPU as managed
        state->managed = true;
      }
    }

    // Initialize the counter for managed GPUs
    unsigned int managedGPUs = 0;

    // Iterate through each GPU
    for (unsigned int i = 0; i < deviceCount; i++) {
      // Get the current state of the GPU
      gpuState * state = &gpuStates[i];

      // If GPU is managed
      if (state->managed) {
        // Buffer to store the GPU name
        char gpuName[256];

        // Retrieve the GPU name
        NVML_CALL(nvmlDeviceGetName(nvmlDevices[i], gpuName, sizeof(gpuName)), errored);

        // Print the managed GPU details
        printf("%u. %s (GPU id = %u)\n", managedGPUs, gpuName, i);

        // Increment the managed GPU counter
        managedGPUs++;
      }
    }

    // If no GPUs are managed, report an error
    if (managedGPUs == 0) {
      // Print error message
      printf("Can't find GPUs to manage!\n");

      // Jump to error handling section
      goto errored;
    }

    // Print the number of GPUs being managed
    printf("Managing %u GPUs...\n", managedGPUs);

    // If clock control is used instead of performance states
    if (clockMode) {
      // Manage the memory clocks only when the user asks for it, as locking them requires an
      // Ampere or newer GPU, while locking the graphics clocks only requires a Volta or newer one
      manageMemoryClocks = clockMemHigh != 0 || clockMemLow != 0;

      // Iterate through each GPU
      for (unsigned int i = 0; i < deviceCount; i++) {
        // Get the current state of the GPU
        gpuState * state = &gpuStates[i];

        // If GPU is unmanaged
        if (!state->managed) {
          // Skip to the next GPU
          continue;
        }

        // Variable to hold the architecture of the GPU
        nvmlDeviceArchitecture_t architecture;

        // Retrieve the architecture of the GPU
        NVML_CALL(nvmlDeviceGetArchitecture(nvmlDevices[i], &architecture), errored);

        // Locked clocks require a Volta or newer GPU, so older ones have to use applications
        // clocks. Checking the architecture is enough to know applications clocks are available:
        // the last driver branch supporting pre-Volta GPUs is 580, which still provides them
        if (architecture < NVML_DEVICE_ARCH_VOLTA) {
          #if NVML_API_VERSION < 14
            // Use applications clocks for this GPU
            state->useApplicationsClocks = true;

            // Print the clock control mechanism used for the GPU
            printf("GPU %u is older than Volta, using applications clocks\n", i);
          #else
            // Print the error message to standard error
            fprintf(stderr, "GPU %u is older than Volta, and this build does not support applications clocks\n", i);

            // Jump to error handling section
            goto errored;
          #endif
        }

        // Retrieve the lowest clocks supported by the GPU
        ASSERT_TRUE(get_lowest_clocks(i), errored);
      }
    }

    // From here on, the clocks may be locked, so they have to be restored on exit
    clocksChanged = clockMode;

    // Iterate through each GPU
    for (unsigned int i = 0; i < deviceCount; i++) {
      // Switch to low performance state
      if (!enter_state(i, performanceStateLow, false)) {
        goto errored;
      }

      // Disable the fan
      ASSERT_TRUE(invoke_fan_script(false, disableFanScript), errored);
    }
  }

  /***** MAIN LOOP *****/
  {
    // Infinite loop to continuously monitor GPU temperature and utilization
    while (shouldRun) {
      /*** TRACK IDLE STATE ***/
      {
        // Flag to track if all GPUs are idle
        bool allIdle = true;

        // Flag to track if any GPU is preventing idle ticks
        bool preventingIdleTick = false;

        // Iterate through each GPU
        for (unsigned int i = 0; i < deviceCount; i++) {
          // Get the current state of the GPU
          gpuState * state = &gpuStates[i];

          // Check if GPU is unmanaged
          if (!state->managed) {
            // Skip to the next GPU
            continue;
          }

          // If the GPU is not in low performance state
          if (state->pstateId != performanceStateLow) {
            // Set the allIdle flag to false
            allIdle = false;
          }

          // If the GPU is preventing idle ticks
          if (state->preventIdleTick) {
            // Set the preventIdleTick flag to true
            preventingIdleTick = true;
          }
        }

        // If all GPUs are idle, increment the idle time counter
        if (allIdle) {
          // If idle time exceeds N iterations
          if (idleTime >= iterationsBeforeIdle) {
            // Disable the fan
            ASSERT_TRUE(invoke_fan_script(false, disableFanScript), errored);
          } else {
            // If not preventing idle tick
            if (!preventingIdleTick) {
              // Increment the idle time counter
              idleTime += 1;
            }
          }
        } else {
          // Reset the idle time counter
          idleTime = 0;
        }
      }

      /*** MAINTAIN KEEPALIVE ***/
      {
        // Check if the keepalive fan script is set
        if (keepaliveFanScript != NULL) {
          // If iterations exceeds N iterations
          if (keepaliveIterations >= iterationsBeforeKeepalive) {
            // Determine the maximum command length
            int maxCommandLength = strlen(keepaliveFanScript) + 32;

            // Variable to hold the command
            char * command;

            // Allocate buffer for command
            SAFE_MALLOC(command, maxCommandLength, errored);

            // Include the fan state in the command
            #ifdef _WIN32
              snprintf(command, maxCommandLength, "set FAN_STATE=%d && %s", fanEnabled, keepaliveFanScript);
            #else
              snprintf(command, maxCommandLength, "FAN_STATE=%d %s", fanEnabled, keepaliveFanScript);
            #endif

            // Execute the fan keepalive script
            int ret = system(command);

            // Free the allocated buffer
            SAFE_FREE(command);

            // Check if the script execution was successful
            if (ret != 0) {
              // Print error message if the script failed
              printf("Fan keepalive script failed with exit code %d\n", ret);
            }

            // Reset the iteration counter
            keepaliveIterations = 0;
          }

          // Increment the iteration counter
          keepaliveIterations += 1;
        }
      }

      // Loop through all devices
      for (unsigned int i = 0; i < deviceCount; i++) {
        // Get the current state of the GPU
        gpuState * state = &gpuStates[i];

        // Retrieve the current temperature of the GPU
        NVML_CALL(nvmlDeviceGetTemperature(nvmlDevices[i], NVML_TEMPERATURE_GPU, &temperature), errored);

        // Check if the GPU temperature exceeds the defined threshold
        if (temperature > temperatureThreshold) {
          // If the GPU is not already in low performance state
          if (state->pstateId != performanceStateLow) {
            // Switch to low performance state
            if (!enter_state(i, performanceStateLow, false)) {
              goto errored;
            }

            // Enable the fan
            ASSERT_TRUE(invoke_fan_script(true, enableFanScript), errored);

            // Prevent idle ticks
            state->preventIdleTick = true;
          }

          // Skip further checks for this iteration
          continue;
        } else {
          // Allow idle ticks
          state->preventIdleTick = false;
        }

        // Retrieve the current utilization rates of the GPU
        NVML_CALL(nvmlDeviceGetUtilizationRates(nvmlDevices[i], &utilization), errored);

        // Check if the GPU utilization is above the defined threshold
        if (utilization.gpu > utilizationThreshold) {
          // If the GPU is not already in high performance state
          if (state->pstateId != performanceStateHigh) {
            // Switch to high performance state
            if (!enter_state(i, performanceStateHigh, true)) {
              goto errored;
            }

            // Enable the fan
            ASSERT_TRUE(invoke_fan_script(true, enableFanScript), errored);
          } else {
            // Reset the iteration counter
            state->iterations = 0;
          }
        } else {
          // If the GPU is not already in low performance state
          if (state->pstateId != performanceStateLow) {
            // If the number of iterations exceeds the threshold
            if (state->iterations > iterationsBeforeSwitch) {
              // Switch to low performance state
              if (!enter_state(i, performanceStateLow, false)) {
                goto errored;
              }
            }

            // Increment the iteration counter
            state->iterations++;
          }
        }
      }

      // Sleep for a defined interval before the next check
      #ifdef _WIN32
        Sleep(sleepInterval);
      #elif __linux__
        usleep(sleepInterval * 1000);
      #endif
    }
  }

  /***** NORMAL EXIT *****/
  {
    // Iterate through each GPU
    for (unsigned int i = 0; i < deviceCount; i++) {
      // If clock control is used instead of performance states
      if (clockMode) {
        // Restore the default clocks, as the configured high performance clocks may be locked ones
        if (!reset_clockstate(i)) {
          goto errored;
        }
      } else {
        // Switch to automatic management of performance state
        if (!enter_pstate(i, 16)) {
          goto errored;
        }
      }

      // Enable the fan
      ASSERT_TRUE(invoke_fan_script(true, enableFanScript), errored);
    }

    // The clocks are restored, so they do not have to be restored again on error
    clocksChanged = false;

    // Notify about the exit
    printf("Exiting...\n");

    // Jump to cleanup section
    goto cleanup;
  }

  errored:
  /***** APPLICATION ERROR OCCURRED *****/
  {
    errorOccurred = true;

    // Locked clocks outlive the process, so restore them before exiting, as the GPUs would
    // otherwise stay at the low performance clocks until they are reset by hand
    if (clocksChanged) {
      // Restore them only once, even if this section is reached again
      clocksChanged = false;

      // Iterate through each GPU
      for (unsigned int i = 0; i < deviceCount; i++) {
        // Restore the default clocks, ignoring failures to try every GPU
        reset_clockstate(i);
      }
    }
  }

  cleanup:
  /***** NVAPI DEINIT *****/
  {
    // Unload NVAPI library if it was initialized
    if (nvapiInitialized) {
      // Set NVAPI initialization flag to false
      nvapiInitialized = false;

      // Unload NVAPI library
      NVAPI_CALL(NvAPI_Unload(), errored);
    }
  }

  /***** NVML DEINIT *****/
  {
    // Shutdown NVML library if it was initialized
    if (nvmlInitialized) {
      // Set NVML initialization flag to false
      nvmlInitialized = false;

      // Shutdown NVML library
      NVML_CALL(nvmlShutdown(), errored);
    }
  }

  /***** RETURN *****/
  {
    return errorOccurred;
  }
}

#ifdef _WIN32
  // Service name
  #define SERVICE_NAME "nvidia-pstated"

  // Service status handle
  static SERVICE_STATUS_HANDLE serviceStatusHandle;

  // Service status structure
  static SERVICE_STATUS serviceStatus;

  static void WINAPI ServiceCtrlHandler(DWORD ctrlCode) {
    switch (ctrlCode) {
      case SERVICE_CONTROL_SHUTDOWN:
      case SERVICE_CONTROL_STOP: {
        // Set the service status to stop pending
        serviceStatus.dwCurrentState = SERVICE_STOP_PENDING;

        // Set the global flag to false to indicate the program should stop running
        shouldRun = false;
      }
    }

    // Update the service status
    SetServiceStatus(serviceStatusHandle, &serviceStatus);
  }

  static void WINAPI ServiceMain(DWORD argc, LPTSTR * argv) {
    // Initialize the service status handle
    serviceStatusHandle = RegisterServiceCtrlHandler(SERVICE_NAME, ServiceCtrlHandler);

    // Set the service type
    serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;

    // Set the service current state
    serviceStatus.dwCurrentState = SERVICE_RUNNING;

    // Set the service's accepted controls
    serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_STOP;

    // Update the service status
    SetServiceStatus(serviceStatusHandle, &serviceStatus);

    // Run the daemon
    int ret = run(__argc, __argv);

    // If the daemon returns an error, set the exit code
    if (ret != 0) {
      // Set the service generic exit code
      serviceStatus.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;

      // Set the service specific exit code
      serviceStatus.dwServiceSpecificExitCode = ret;
    }

    // Set the service status to stopped
    serviceStatus.dwCurrentState = SERVICE_STOPPED;

    // Update the service status
    SetServiceStatus(serviceStatusHandle, &serviceStatus);
  }
#endif

int main(int argc, char * argv[]) {
  // If on Windows
  #ifdef _WIN32
    // Iterate through command-line arguments
    for (unsigned int i = 1; i < argc; i++) {
      // Check if the option is "-s" or "--service"
      if ((IS_OPTION("-s") || IS_OPTION("--service"))) {
        // Create a service table entry
        SERVICE_TABLE_ENTRY serviceTableEntry[] = { { SERVICE_NAME, ServiceMain }, { NULL, NULL } };

        // Start the service control dispatcher
        StartServiceCtrlDispatcher(serviceTableEntry);

        // Return 0 to indicate success
        return 0;
      }
    }
  #endif

  // Run the daemon
  return run(argc, argv);
}
