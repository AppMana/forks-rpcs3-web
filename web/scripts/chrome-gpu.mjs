import { existsSync, statfsSync } from "node:fs";

// Playwright normally puts Chrome shared buffers in the temporary directory.
// For Linux checkpoint diagnostics, allow /dev/shm when it has room for a
// 4 GiB wasm32 memory plus another 4 GiB of headroom for Chrome and the GPU.
export function useChromeShm({ checkpoint, override, platform = process.platform, statfs = statfsSync }) {
  if (platform !== "linux") return false;
  if (override !== undefined) return override === "1";
  if (!checkpoint) return false;
  try {
    const { bsize, bavail } = statfs("/dev/shm");
    return bsize * bavail >= 8 * 1024 ** 3;
  } catch {
    return false;
  }
}

const NVIDIA_VULKAN_ICD = "/usr/share/vulkan/icd.d/nvidia_icd.json";
if (!process.env.VK_ICD_FILENAMES && existsSync(NVIDIA_VULKAN_ICD)) {
  process.env.VK_ICD_FILENAMES = NVIDIA_VULKAN_ICD;
}

export function hardwareChromeEnv(baseEnv = process.env) {
  return {
    ...baseEnv,
    ...(existsSync(NVIDIA_VULKAN_ICD) ? { VK_ICD_FILENAMES: baseEnv.VK_ICD_FILENAMES || NVIDIA_VULKAN_ICD } : {}),
  };
}

// Keep ANGLE and Chromium's Vulkan device shared. Without VulkanFromANGLE this host renders
// correctly but WebGPU canvas -> ImageBitmap -> 2D readback returns transparent pixels.
// probe-canvas-readback.mjs independently checks snapshots against GPU-buffer readback.
// In headless mode on Linux, --use-gl=angle and --disable-vulkan-surface bind ANGLE/Dawn
// directly to the physical Vulkan ICD without requiring an X11/Wayland display surface.
export function hardwareChromeArgs(mode = process.env.RPCS3_CHROME_GPU || "shared-vulkan", { headless = process.env.RPCS3_HEADED !== "1" } = {}) {
  const surfaceFlags = headless ? ["--disable-vulkan-surface"] : [];
  const backends = {
    "shared-vulkan": ["--use-gl=angle", "--use-angle=vulkan", "--enable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE", ...surfaceFlags],
    "headless-vulkan": ["--headless=new", "--use-gl=angle", "--use-angle=vulkan", "--enable-features=Vulkan,DefaultANGLEVulkan,VulkanFromANGLE", "--disable-vulkan-surface"],
    "legacy-vulkan": ["--use-gl=angle", "--enable-features=Vulkan", "--use-angle=vulkan", ...surfaceFlags],
    "vulkan-gl": ["--enable-features=Vulkan", "--use-angle=gl"],
  };
  if (!backends[mode]) throw new Error(`unknown Chrome GPU configuration: ${mode}`);
  return ["--no-sandbox", "--enable-unsafe-webgpu", "--enable-webgpu-developer-features", "--ignore-gpu-blocklist", ...backends[mode]];
}
