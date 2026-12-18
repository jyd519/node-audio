/**
 * audio-file-checker.js
 * 遍历目录中所有音频文件，从文件名提取 permit 作为解密密码，检查音量和时长
 *
 * 文件名格式: <permit>_<其他部分>.<ext>  (如: ABC123_recording.mp3)
 *
 * 用法: node audio-file-checker.js <目录路径> [--ext mp3,wav,ogg,webm] [--json] [--only-abnormal]
 */
const path = require("path");
const fs = require("fs");
const readline = require("readline");

// Function that pauses execution until any key is pressed
const waitForKey = () => {
  return new Promise((resolve) => {
    // Prepare readline to listen for individual keystrokes
    readline.emitKeypressEvents(process.stdin);

    // Enable raw mode to instantly capture input without waiting for 'Enter'
    if (process.stdin.isTTY) {
      process.stdin.setRawMode(true);
    }

    // Resume standard input stream execution
    process.stdin.resume();

    // Set up a one-time event listener for the next keypress
    process.stdin.once("keypress", (chunk, key) => {
      // Handle the standard terminating combination Ctrl+C
      if (key && key.ctrl && key.name === "c") {
        process.exit();
      }

      // Turn off raw mode to restore normal terminal behaviors
      if (process.stdin.isTTY) {
        process.stdin.setRawMode(false);
      }
      process.stdin.pause();

      // Resolve the promise, yielding the caught key information
      resolve(key || chunk);
    });
  });
};
// =================== 配置 ===================
const VOLUME_THRESHOLD = -50;
const AUDIO_EXTENSIONS = new Set([
  ".mp3",
  ".wav",
  ".ogg",
  ".webm",
  ".m4a",
  ".aac",
  ".flac",
  ".opus",
]);

// =================== 加载 audio.node ===================
function loadAudioAddon() {
  const arch = process.arch === "x64" ? "win64" : "win32";
  const searchPaths = [
    process.env.ADDON,
    process.resourcesPath && path.join(process.resourcesPath, "audio.node"),
    process.execPath && path.join(path.dirname(process.execPath), "audio.node"),
    path.resolve(`./app/addon/${arch}/audio.node`),
    path.resolve("./audio.node"),
  ].filter(Boolean);

  for (const p of searchPaths) {
    if (fs.existsSync(p)) {
      console.log(`[INFO] 加载 audio.node: ${p}`);
      return require(p);
    }
  }
  throw new Error(
    `audio.node 未找到，已搜索:\n${searchPaths.map((p) => "  - " + p).join("\n")}`,
  );
}

// =================== 从文件名提取 permit ===================
function extractPermit(filePath) {
  const basename = path.basename(filePath, path.extname(filePath));
  const idx = basename.indexOf("_");
  if (idx <= 0) {
    return null;
  }
  return basename.substring(0, idx);
}

// =================== 递归遍历文件 ===================
function walkDir(dir, exts) {
  const results = [];
  const entries = fs.readdirSync(dir, { withFileTypes: true });
  for (const entry of entries) {
    const fullPath = path.join(dir, entry.name);
    if (entry.isDirectory()) {
      results.push(...walkDir(fullPath, exts));
    } else if (entry.isFile()) {
      const ext = path.extname(entry.name).toLowerCase();
      if (exts.has(ext)) {
        results.push(fullPath);
      }
    }
  }
  return results;
}

// =================== 检查单个文件 ===================
function checkFile(audio, filePath) {
  const permit = extractPermit(filePath);
  const opts = permit ? { password: permit } : undefined;
  const result = {
    file: filePath,
    permit,
    volume: null,
    duration: null,
    error: null,
    abnormal: false,
  };

  if (!permit) {
    result.error = "无法从文件名提取 permit（格式应为 permit_xxx.ext）";
    result.abnormal = true;
    return result;
  }

  try {
    const volInfo = audio.get_audio_volume_info(filePath, opts);
    if (volInfo.status === 0) {
      result.volume = { mean: volInfo.mean_volume, max: volInfo.max_volume };
      result.abnormal = volInfo.mean_volume <= VOLUME_THRESHOLD;
    } else {
      result.error = `get_audio_volume_info status=${volInfo.status}`;
      result.abnormal = true;
    }
  } catch (e) {
    result.error = `音量检测异常: ${e.message}`;
    result.abnormal = true;
  }

  try {
    const durInfo = audio.get_audio_duration(filePath, opts);
    if (durInfo.duration !== undefined) {
      result.duration = durInfo.duration;
    }
  } catch (e) {
    if (!result.error) {
      result.error = `时长检测异常: ${e.message}`;
    }
  }

  return result;
}

// =================== 单轮检测 ===================
function runOnce(audio, targetDir, exts, onlyAbnormal) {
  const files = walkDir(targetDir, exts);
  console.log(`[INFO] 找到 ${files.length} 个音频文件\n`);

  if (files.length === 0) {
    console.log("未找到任何音频文件。");
    return { total: 0, abnormal: 0, errors: 0 };
  }

  let abnormalCount = 0;
  let errorCount = 0;

  for (let i = 0; i < files.length; i++) {
    const result = checkFile(audio, files[i]);

    if (result.abnormal) abnormalCount++;
    if (result.error) errorCount++;

    if (!onlyAbnormal || result.abnormal) {
      const status = result.abnormal ? "❌ 异常" : "✅ 正常";
      const relPath = path.relative(targetDir, result.file);
      const vol = result.volume
        ? `mean=${result.volume.mean.toFixed(2)}dB, max=${result.volume.max.toFixed(2)}dB`
        : "N/A";
      const dur =
        result.duration !== null ? `${result.duration.toFixed(1)}s` : "N/A";
      const err = result.error ? ` [${result.error}]` : "";
      console.log(`[${i + 1}/${files.length}] ${status} ${relPath}`);
      console.log(
        `    permit: ${result.permit || "N/A"} | 音量: ${vol} | 时长: ${dur}${err}`,
      );
    }
  }

  return { total: files.length, abnormal: abnormalCount, errors: errorCount };
}

// =================== 主程序（循环检测） ===================
function main() {
  const args = process.argv.slice(2);
  if (args.length === 0 || args.includes("--help")) {
    console.log(`
用法: node test.js <目录路径> [选项]

文件名格式: <permit>_<其他内容>.<ext>
  permit 会自动从文件名第一个下划线前的部分提取，作为解密密码

循环模式: 一轮检测完成后自动开始下一轮，不停止（Ctrl+C 退出）

选项:
  --ext <exts>        音频扩展名，逗号分隔 (默认: mp3,wav,ogg,webm,m4a,aac,flac,opus)
  --only-abnormal     仅显示异常文件
  --interval <ms>     两轮之间的间隔毫秒数 (默认: 1000)
  --help              显示帮助
    `);
    process.exit(0);
  }

  const targetDir = path.resolve(args[0]);
  if (!fs.existsSync(targetDir)) {
    console.error(`[ERROR] 目录不存在: ${targetDir}`);
    process.exit(1);
  }

  const onlyAbnormal = args.includes("--only-abnormal");
  let exts = AUDIO_EXTENSIONS;

  const extIdx = args.indexOf("--ext");
  if (extIdx !== -1 && args[extIdx + 1]) {
    exts = new Set(
      args[extIdx + 1].split(",").map((e) => (e.startsWith(".") ? e : "." + e)),
    );
  }

  let interval = 1000;
  const intervalIdx = args.indexOf("--interval");
  if (intervalIdx !== -1 && args[intervalIdx + 1]) {
    interval = parseInt(args[intervalIdx + 1], 10) || 1000;
  }

  const audio = loadAudioAddon();

  console.log(`[INFO] 扫描目录: ${targetDir}`);
  console.log(`[INFO] 音频扩展名: ${[...exts].join(", ")}`);
  console.log(`[INFO] 解密密码来源: 文件名中 permit（第一个 _ 前的部分）`);
  console.log(`[INFO] 模式: 循环检测（间隔 ${interval}ms），Ctrl+C 退出`);
  console.log("");

  let round = 0;

  async function loop() {
    round++;
    console.log(`\n${"=".repeat(50)}`);
    console.log(`  第 ${round} 轮检测  |  ${new Date().toLocaleString()}`);
    console.log(`${"=".repeat(50)}\n`);

    // await waitForKey();
    const { total, abnormal, errors } = runOnce(
      audio,
      targetDir,
      exts,
      onlyAbnormal,
    );

    console.log(`\n---------- 第 ${round} 轮汇总 ----------`);
    console.log(
      `总文件数: ${total} | 正常: ${total - abnormal} | 异常: ${abnormal}${errors > 0 ? ` | 错误: ${errors}` : ""}`,
    );
    console.log(`判定阈值: mean_volume <= ${VOLUME_THRESHOLD}dB 视为异常`);

    setTimeout(loop, interval);
  }

  loop();
}

main();
