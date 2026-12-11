#pragma once

#include "../AudioEngine/AudioDeviceState.h"
#include "../AudioEngine/ExportSettings.h"
#include "State.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

class UserSettings;

namespace midi {

/**
    Responsibilities: 应用状态、播放命令和插件任务调度；界面只持有快照及命令入口。
    Ownership: 独占音频引擎、设备服务、插件目录和播放列表；界面不得延长内部引用寿命。
    Concurrency: 构造、析构及界面命令在 JUCE 消息线程执行；`scan`、`runExport`
    可在调用方工作线程同步执行。调用方必须在析构前结束这两类外部任务。
    Ordering: 析构取消并等待内部插件任务，再释放设备回调和音频引擎。
    Failures: 业务拒绝通过返回值和错误查询接口报告；异步命令的受理结果与执行结果分开。
*/
class Core {
public:
  // Trust Boundary: `runExport` 在借用插件前校验绝对路径、编码参数和尾音范围。
  // 采样率单位为整数 Hz；参数默认值仅用于初始化导出界面，不替代无效请求中的值。
  struct ExportRequest {
    std::wstring sourcePath;
    std::wstring targetPath;
    ExportSettings settings;
  };

  // Ownership: settings 由应用持有，寿命覆盖 Core。
  // Side effect: 读取插件缓存并尝试打开音频设备；设备失败记录在 `state().audio`。
  explicit Core(UserSettings &settings);
  ~Core();

  Core(const Core &) = delete;
  Core &operator=(const Core &) = delete;

  // Postconditions: 返回脱离内部对象寿命的值快照；调用方不得跨多次查询假设状态未变。
  // Concurrency: 状态读取可与核心命令并发；`state` 不复制插件、曲目数组。
  AppState state() const;
  PlaylistState playlistState() const;

  // 在用户拖动进度条期间暂停自动续播。
  void setScrubbing(bool active);

  // Concurrency: 同步扫描在调用线程执行，取消回调也在该线程调用。
  // 目录成功发布后，moduleErrors 按模块报告未能加载的插件。
  juce::Result scan(std::function<bool()> shouldCancel = {},
                    juce::StringArray *moduleErrors = nullptr);
  // Postconditions: 返回当前目录副本；目录变更后由界面按需重新读取。
  std::vector<PluginInfo> plugins() const;
  // Preconditions: 消息线程调用；`loadAsync` 的 `id` 来自 `plugins()`，回调自行约束界面对象寿命。
  // Postconditions: 返回受理结果；执行结果在消息线程交付给 completion。
  // Ownership: 上次使用的插件属于界面偏好；调用方在成功后保存，并独立处理保存失败。
  // Failures: 受理失败或析构取消后不交付回调。
  using CommandCompletion = std::function<void(juce::Result)>;
  juce::Result loadAsync(const PluginId &id, CommandCompletion completion);
  juce::Result unloadAsync(CommandCompletion completion);
  juce::Result editorAsync(CommandCompletion completion);
  // Ordering: 会话忙时记录关闭请求，空闲后处理；重复请求合并。
  void closeEditor();
  // Postconditions: 下面的插件查询返回独立值，`pluginError` 是进程诊断。
  bool hasPluginLoaded() const;
  std::wstring loadedPluginName() const;
  bool workerCrashed() const;
  std::wstring pluginError() const;
  // Concurrency: 只置取消标记并唤醒命令等待；不在调用线程销毁进程或共享内存。
  void cancelPendingPluginOperation();

  // Preconditions: 消息线程传入本机 MIDI 路径；完整解析在后台执行，完成回调在消息线程交付。
  // Postconditions: 返回受理结果；成功解析后更新曲目/列表并按插件状态安排播放。
  // Failures: 解析失败保留原曲目，诊断通过 `state().transport.lastError` 查询。
  bool openMidi(const std::wstring &path, std::function<void(bool)> completion = {});
  // Ordering: 无插件时在释放核心锁后调用 `onPluginMissing`；该回调只负责发起加载交互。
  bool openMidiFromShell(const std::wstring &path,
                         std::function<void()> onPluginMissing,
                         std::function<void(bool)> completion = {});
  // Preconditions: 播放需要已加载插件及有效序列，切曲需要有效目标列表项；导出或插件音频变更期间不启动播放。
  // Ordering: 暂停、停止及显式播放使旧延迟播放请求失效；`pause` 保留位置，`stop` 回到开头。
  void play();
  void pause();
  void togglePlay();
  void stop();
  void next();
  void prev();
  void playTrack(TrackId id);
  // Postconditions: `ratio` 限制在 [0,1] 后转换为采样位置；音频线程在后续块应用最新请求。
  // Failures: 无有效时长或正在导出时保留播放位置。
  void seek(double ratio);
  // Preconditions: `value` 是线性音频增益；调用方负责滑块值的音量曲线换算和设置持久化。
  // Postconditions: 增益限制在 [0,1]；导出期间保留原增益。
  void volume(float value);
  // Postconditions: 索引为当前列表项或 -1。
  int currentTrackIndex() const;

  // Preconditions: 文件必须存在且扩展名为 .mid/.midi；索引使用当前列表顺序。
  // Postconditions: 接受的变更同步维护当前索引；批量添加返回新增数量并排除重复项。
  // Failures: 导出期间拒绝修改；无效文件、索引或重复项返回 `false`/0，查询未命中返回 -1。
  juce::Result addToPlaylist(const std::wstring &path);
  int addFilesToPlaylist(const std::vector<std::wstring> &paths);
  bool removeTrack(TrackId id);
  bool moveTrack(TrackId id, int toIndex);
  juce::Result refreshTrack(int index);
  int findTrackIndex(const std::wstring &path) const;
  bool clearPlaylist();
  // Postconditions: 持久化编号 1..4 对应 `PlaybackMode`；其他编号按当前实现归一为连续播放。
  void setPlayMode(int mode);
  std::wstring trackFile(TrackId id) const;
  // Postconditions: 成功保存/加载后更新列表路径；加载只发布完整校验后的列表。
  // Failures: 返回 `false` 并通过 `lastPlaylistError` 提供文件错误；导出期间直接拒绝。
  bool saveList(const std::wstring &path);
  bool loadList(const std::wstring &path);
  std::wstring lastPlaylistError() const;

  // Postconditions: 返回当前可选的导出曲目及重新映射的当前曲目索引，同步标记已移走的文件。
  PlaylistState exportPlaylistState() const;

  // Postconditions: 可用性为最近发布状态；首次运行和设备恢复标记仅描述本次启动。
  bool hasAudioDevice() const;
  bool isFirstRunAudio() const;
  bool wasDeviceRestoredWithFallback() const;
  // Preconditions: 消息线程调用；`rescan=true` 会同步枚举设备。快照不转移设备对象所有权。
  AudioDeviceState audioDeviceState(bool rescan = false);
  // Postconditions: 空字符串表示配置及保存成功；失败返回诊断，设备可能已切换但保存失败。
  // Concurrency: 插件任务、导出或其他设备配置期间拒绝修改；原生控制面板可运行嵌套消息循环。
  // 驱动释放和重新打开跨越消息循环，完成回调在消息线程执行。
  void setAudioDriverAsync(const juce::String &name,
                           std::function<void(juce::String)> completion);
  juce::String
  configureAudioDevice(const juce::AudioDeviceManager::AudioDeviceSetup &setup);
  juce::String showAudioControlPanel();
  // Side effect: 向当前设备播放测试音；插件任务或导出期间忽略请求。
  void playTestSound();
  // Ownership: 监听器归调用方所有；须在消息线程注册，并在监听器或 `Core` 析构前移除。
  void addAudioDeviceListener(juce::ChangeListener *listener);
  void removeAudioDeviceListener(juce::ChangeListener *listener);

  // Preconditions: 调用方保证 `Core` 和回调存活至同步调用返回；回调不得直接操作界面控件。
  // Ordering: 借用插件离线渲染，随后恢复实时配置；回调在调用线程执行。
  // Postconditions: 每个调用返回自己的诊断及文件提交状态。
  ExportOutcome runExport(const ExportRequest &request,
                          std::function<void(float)> onProgress = {},
                          std::function<bool()> shouldCancel = {});

private:
  struct Impl;
  std::unique_ptr<Impl> impl;
};

} // namespace midi
