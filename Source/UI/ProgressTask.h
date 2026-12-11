#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>

// 主窗口持有任务，JUCE 在工作线程退出后将结果交给消息线程。
// 使用 launchThread 让应用只有一个消息循环，系统退出时仍可直接取消并等待任务。
template <class Result>
class ProgressTask final : public juce::ThreadWithProgressWindow {
public:
  using Work = std::function<Result(juce::ThreadWithProgressWindow &)>;
  using Completion = std::function<void(Result, bool)>;

  ProgressTask(juce::Component &owner, const juce::String &title,
               Result startFailure, Work function, Completion callback)
      : ThreadWithProgressWindow(title, true, true, -1, L"取消", &owner),
        outcome(std::move(startFailure)), work(std::move(function)),
        completion(std::move(callback)) {}

private:
  void run() override { outcome = work(*this); }

  void threadComplete(bool cancelled) override {
    // 回调可以释放主窗口持有的任务，调用后不得再访问成员。
    auto finished = std::move(completion);
    finished(std::move(outcome), cancelled);
  }

  Result outcome;
  Work work;
  Completion completion;
};
