#include "PluginScanProcess.h"
#include "PluginListSupport.h"
#include "WorkerPath.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <thread>
#include <utility>

namespace PluginBridge {
namespace {

constexpr auto scanProgressAttribute = "midiPlayerScanProgress";
constexpr auto scanExcludedModuleTag = "SCAN_EXCLUDED_MODULE";
constexpr auto scanModuleErrorTag = "SCAN_MODULE_ERROR";
constexpr int scanRequestFailureExitCode = 0x4d505343;

// Postconditions: 汇总系统、用户及便携目录；只枚举路径，不创建目录或加载插件。
juce::FileSearchPath getVst3SearchPaths(juce::AudioPluginFormat &format) {
  const auto exe =
      juce::File::getSpecialLocation(juce::File::currentExecutableFile);
  const auto exeDir = exe.getParentDirectory();
  juce::FileSearchPath searchPath;
  const bool portable = exeDir.getChildFile("portable.dat").existsAsFile() ||
                        exeDir.getChildFile("portable_debug.dat").existsAsFile();
  if (portable) {
    const auto localVst3 = exeDir.getChildFile("VST3");
    if (localVst3.isDirectory())
      searchPath.add(localVst3);
  }

  searchPath.addPath(format.getDefaultLocationsToSearch());
  const juce::File commonFiles("C:\\Program Files\\Common Files");
  if (commonFiles.isDirectory())
    searchPath.add(commonFiles.getChildFile("VST3"));

  searchPath.add(
      juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory)
          .getChildFile("VST3"));

  const juce::StringArray additionalPaths = {
      "C:\\Program Files\\VSTPlugins",
      "C:\\Program Files\\Steinberg\\VSTPlugins",
      "C:\\Program Files\\Native Instruments",
      "C:\\Program Files\\Common Files\\Native Instruments\\VST3",
      "C:\\VST3", "C:\\VSTPlugins"};
  for (const auto &path : additionalPaths) {
    const juce::File directory(path);
    if (directory.isDirectory())
      searchPath.add(directory);
  }

  searchPath.removeRedundantPaths();
  return searchPath;
}

juce::Array<juce::PluginDescription>
cachedTypesForModule(const juce::KnownPluginList &list, const juce::File &module) {
  auto types = list.getTypes();
  types.removeIf([&](const auto &type) {
    const auto path = juce::File::createFileWithoutCheckingPath(type.fileOrIdentifier);
    // JUCE 的快速扫描登记包路径，加载工厂扫描可能登记包内的二进制路径。
    return type.pluginFormatName != "VST3" ||
           (path != module && !path.isAChildOf(module));
  });
  return types;
}

bool moduleIsUnchanged(const juce::File &module,
                       const juce::Array<juce::PluginDescription> &cachedTypes,
                       juce::AudioPluginFormat &format) {
  if (cachedTypes.isEmpty() ||
      std::any_of(cachedTypes.begin(), cachedTypes.end(), [&](const auto &type) {
        return format.pluginNeedsRescanning(type);
      }))
    return false;

  if (!module.isDirectory())
    return true;

  // 包顶层的时间可能保持不变。检测二进制和 JUCE 支持的两处元数据文件。
  const auto contents = module.getChildFile("Contents");
  const auto binaries = contents.getChildFile("x86_64-win");
  const auto resources = contents.getChildFile("Resources");
  auto moduleFiles = binaries.findChildFiles(juce::File::findFiles, false, "*.vst3");
  moduleFiles.add(contents);
  moduleFiles.add(binaries);
  moduleFiles.add(resources);
  moduleFiles.add(resources.getChildFile("moduleinfo.json"));
  moduleFiles.add(contents.getChildFile("moduleinfo.json"));
  auto latestChange = module.getLastModificationTime();
  for (const auto &file : moduleFiles)
    latestChange = std::max({latestChange, file.getLastModificationTime(),
                             file.getCreationTime()});
  return std::all_of(cachedTypes.begin(), cachedTypes.end(), [&](const auto &type) {
    return type.lastInfoUpdateTime >= latestChange;
  });
}

juce::Result writeScannerXml(const juce::XmlElement &xml, const juce::File &file) {
  // 父进程持有此临时文件，子进程退出后才读取，直接写入可避免异常退出留下额外文件。
  juce::FileOutputStream stream(file, 0);
  if (stream.failedToOpen())
    return stream.getStatus();
  const auto content = xml.toString();
  if (!stream.write(content.toRawUTF8(), content.getNumBytesAsUTF8()))
    return stream.getStatus().failed()
               ? stream.getStatus()
               : juce::Result::fail(L"未完整写入插件扫描文件: " + file.getFullPathName());
  stream.flush();
  return stream.getStatus();
}

// Preconditions: 只在扫描子进程使用；插件发现可能执行第三方代码。
// Failures: 输入或输出无效时返回失败，由父进程保留原目录。
juce::Result scanPluginListInCurrentProcess(const juce::File &inputFile,
                                            const juce::File &outputFile) {
  const auto input = juce::XmlDocument::parse(inputFile);
  if (input == nullptr || !input->hasTagName("KNOWNPLUGINS"))
    return juce::Result::fail(L"插件扫描输入目录无效。");
  const auto progressPath = input->getStringAttribute(scanProgressAttribute);
  if (!juce::File::isAbsolutePath(progressPath))
    return juce::Result::fail(L"插件扫描进度文件路径无效。");
  const juce::File progressFile(progressPath);

  juce::KnownPluginList list;
  list.recreateFromXml(*input);
  juce::AudioPluginFormatManager formats;
  formats.addFormat(std::make_unique<juce::VST3PluginFormat>());
  removeMissingPluginTypes(list, formats);

  juce::StringArray excludedModules;
  for (auto *excluded : input->getChildWithTagNameIterator(scanExcludedModuleTag))
    excludedModules.add(excluded->getStringAttribute("path"));

  auto &format = *formats.getFormat(0);
  auto modules = format.searchPathsForPlugins(getVst3SearchPaths(format), true, false);
  modules.removeDuplicates(true);
  juce::StringArray errors;
  for (const auto &path : modules) {
    if (excludedModules.contains(path, true))
      continue;
    if (list.getBlacklistedFiles().contains(path, true)) {
      errors.add(path + L"\n此模块已在插件目录中禁用。");
      continue;
    }
    const juce::File module(path);
    const auto previous = cachedTypesForModule(list, module);
    if (moduleIsUnchanged(module, previous, format))
      continue;

    // Ordering: 进入第三方模块前写明当前路径，正常返回后删去记录。
    juce::XmlElement progress("SCANNING_MODULE");
    progress.setAttribute("path", path);
    if (const auto result = writeScannerXml(progress, progressFile); result.failed())
      return result;
    juce::OwnedArray<juce::PluginDescription> found;
    format.findAllTypesForFile(found, path);
    if (!progressFile.deleteFile())
      return juce::Result::fail(L"无法清除插件扫描进度: " + progressPath);

    if (found.isEmpty()) {
      errors.add(path + L"\n未读取到可用的 VST3 插件类型。");
      continue;
    }
    // 只有成功取得模块的完整类型集合后，才替换该模块的旧记录。
    for (const auto &type : previous)
      list.removeType(type);
    for (const auto *type : found)
      list.addType(*type);
  }

  auto output = list.createXml();
  if (output == nullptr)
    return juce::Result::fail(L"无法生成插件扫描结果。");
  for (const auto &error : errors)
    output->createNewChildElement(scanModuleErrorTag)->addTextElement(error);
  return writeScannerXml(*output, outputFile);
}

struct ScannerRun {
  juce::Result result;
  bool abnormalExit = false;
};

ScannerRun runScannerProcess(const juce::StringArray &args,
                             const juce::File &transcriptFile,
                             const std::function<bool()> &shouldCancel) {
  if (shouldCancel && shouldCancel())
    return {juce::Result::fail(L"插件扫描已取消。")};

  juce::FileOutputStream transcript(transcriptFile);
  if (!transcript.openedOk())
    return {transcript.getStatus()};

  juce::ChildProcess process;
  if (!process.start(args, juce::ChildProcess::wantStdOut |
                               juce::ChildProcess::wantStdErr))
    return {juce::Result::fail(L"无法启动插件扫描子进程。")};

  std::thread drain;
  try {
    // 持续读取管道，避免等待退出时与子进程的日志写入互相阻塞。
    drain = std::thread([&] {
      std::array<char, 4096> buffer;
      for (;;) {
        const int bytes = process.readProcessOutput(buffer.data(),
                                                    static_cast<int>(buffer.size()));
        if (bytes <= 0)
          break;
        if (transcript.getStatus().wasOk())
          transcript.write(buffer.data(), static_cast<size_t>(bytes));
      }
      transcript.flush();
    });
  } catch (const std::system_error &error) {
    process.kill();
    process.waitForProcessToFinish(-1);
    return {juce::Result::fail(juce::String(L"无法启动扫描日志读取线程: ") + error.what())};
  }

  bool cancellationRequested = false;
  bool terminationFailed = false;
  while (!process.waitForProcessToFinish(50)) {
    if (!shouldCancel || !shouldCancel())
      continue;
    cancellationRequested = true;
    terminationFailed = !process.kill() && process.isRunning();
    process.waitForProcessToFinish(-1);
    break;
  }
  drain.join();

  if (terminationFailed)
    return {juce::Result::fail(L"无法终止插件扫描子进程。")};
  if (cancellationRequested || (shouldCancel && shouldCancel()))
    return {juce::Result::fail(L"插件扫描已取消。")};
  if (transcript.getStatus().failed())
    return {transcript.getStatus()};
  if (const auto exitCode = process.getExitCode(); exitCode != 0) {
    auto message = L"插件扫描子进程异常退出 (" + juce::String(exitCode) + L")。";
    const auto diagnostic = transcriptFile.loadFileAsString().trim();
    if (diagnostic.isNotEmpty())
      message += "\n" + diagnostic;
    return {juce::Result::fail(message), exitCode != scanRequestFailureExitCode};
  }
  return {juce::Result::ok()};
}

} // namespace

// Contract: 识别扫描标志只决定入口分流，不证明后续路径参数有效。
bool isPluginScanCommandLine(const juce::String &commandLine) {
  juce::StringArray args;
  args.addTokens(commandLine, true);
  return args.contains(pluginScanCommandLineFlag);
}

// Postconditions: 命中扫描标志即返回 `true` 并安排退出；执行成败通过进程退出码报告。
bool runPluginScanIfRequested(const juce::String &commandLine) {
  juce::StringArray args;
  args.addTokens(commandLine, true);
  const int flagIndex = args.indexOf(pluginScanCommandLineFlag);
  if (flagIndex < 0)
    return false;

  if (flagIndex + 2 >= args.size()) {
    if (auto *application = juce::JUCEApplicationBase::getInstance())
      application->setApplicationReturnValue(scanRequestFailureExitCode);
    juce::MessageManager::callAsync([] { juce::JUCEApplicationBase::quit(); });
    return true;
  }

  const juce::File input(args[flagIndex + 1].unquoted());
  const juce::File output(args[flagIndex + 2].unquoted());
  const auto result = scanPluginListInCurrentProcess(input, output);
  if (result.failed())
    std::fputs(result.getErrorMessage().toRawUTF8(), stderr);
  if (auto *application = juce::JUCEApplicationBase::getInstance())
    application->setApplicationReturnValue(result.wasOk() ? 0 : scanRequestFailureExitCode);
  juce::MessageManager::callAsync([] { juce::JUCEApplicationBase::quit(); });
  return true;
}

juce::Result scanPluginListInChildProcess(
    const juce::KnownPluginList &source, juce::KnownPluginList &destination,
    const std::function<bool()> &shouldCancel, const juce::File &executableOverride,
    juce::StringArray *moduleErrors) {
  juce::TemporaryFile input(".xml");
  const auto request = source.createXml();
  if (request == nullptr)
    return juce::Result::fail(L"无法创建插件扫描输入文件。");

  const auto executable = executableOverride == juce::File{}
                              ? WorkerPath::resolve() : executableOverride;
  if (!executable.existsAsFile())
    return juce::Result::fail(L"未找到插件扫描子进程。");

  juce::StringArray excludedModules, errors;
  for (;;) {
    juce::TemporaryFile progress(".xml"), output(".xml"), transcript(".log");
    request->setAttribute(scanProgressAttribute, progress.getFile().getFullPathName());
    if (!request->writeTo(input.getFile()))
      return juce::Result::fail(L"无法写入插件扫描输入文件。");

    const juce::StringArray args{executable.getFullPathName(), pluginScanCommandLineFlag,
                                 input.getFile().getFullPathName(),
                                 output.getFile().getFullPathName()};
    auto run = runScannerProcess(args, transcript.getFile(), shouldCancel);
    if (run.result.wasOk()) {
      const auto xml = juce::XmlDocument::parse(output.getFile());
      if (xml != nullptr && xml->hasTagName("KNOWNPLUGINS")) {
        if (shouldCancel && shouldCancel())
          return juce::Result::fail(L"插件扫描已取消。");
        for (auto *warning : xml->getChildWithTagNameIterator(scanModuleErrorTag))
          errors.add(warning->getAllSubText());
        destination.recreateFromXml(*xml);
        if (moduleErrors != nullptr)
          *moduleErrors = std::move(errors);
        return juce::Result::ok();
      }
      // 某些插件会直接结束进程并返回 0。没有完整目录时仍结合进度记录判断。
      run = {juce::Result::fail(L"插件扫描子进程退出时未生成有效目录。"), true};
    }

    if (!run.abnormalExit)
      return run.result;
    const auto marker = juce::XmlDocument::parse(progress.getFile());
    if (marker == nullptr || !marker->hasTagName("SCANNING_MODULE"))
      return run.result;
    const auto module = marker->getStringAttribute("path");
    if (!juce::File::isAbsolutePath(module) || excludedModules.contains(module, true))
      return run.result;

    // 每次恢复必须有本次进入模块的进度记录，并从后续尝试移除该模块。
    excludedModules.add(module);
    errors.add(module + "\n" + run.result.getErrorMessage());
    request->createNewChildElement(scanExcludedModuleTag)->setAttribute("path", module);
  }
}

} // namespace PluginBridge
