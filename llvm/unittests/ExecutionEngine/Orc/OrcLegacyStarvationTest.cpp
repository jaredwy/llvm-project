//===-- OrcLegacyStarvationTest.cpp - ORCv2 thread-pool starvation test ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "OrcTestCommon.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/ExecutorProcessControl.h"
#include "llvm/ExecutionEngine/Orc/TaskDispatch.h"
#include "llvm/Support/Error.h"
#include "gtest/gtest.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>

using namespace llvm;
using namespace llvm::orc;

#if LLVM_ENABLE_THREADS

namespace {

class WorkerRendezvous {
public:
  explicit WorkerRendezvous(size_t Expected) : Expected(Expected) {}

  void arriveAndWait() {
    std::unique_lock<std::mutex> Lock(M);
    if (++Arrived >= Expected) {
      CV.notify_all();
      return;
    }
    CV.wait(Lock, [&] { return Arrived >= Expected; });
  }

  size_t arrived() const {
    std::lock_guard<std::mutex> Lock(M);
    return Arrived;
  }

private:
  size_t Expected;
  mutable std::mutex M;
  std::condition_variable CV;
  size_t Arrived = 0;
};

class AutoResolveMU final : public MaterializationUnit {
public:
  AutoResolveMU(SymbolStringPtr Name, ExecutorAddr Addr)
      : MaterializationUnit(
            Interface({{Name, JITSymbolFlags::Exported}}, nullptr)),
        Name(std::move(Name)), Addr(Addr) {}

  StringRef getName() const override { return "AutoResolveMU"; }

  void materialize(std::unique_ptr<MaterializationResponsibility> R) override {
    cantFail(R->notifyResolved({{Name, {Addr, JITSymbolFlags::Exported}}}));
    cantFail(R->notifyEmitted({}));
  }

  void discard(const JITDylib &, const SymbolStringPtr &) override {}

private:
  SymbolStringPtr Name;
  ExecutorAddr Addr;
};

class BlockingRecursiveMU final : public MaterializationUnit {
public:
  BlockingRecursiveMU(ExecutionSession &ES, JITDylib &JD,
                      SymbolStringPtr SelfName, SymbolStringPtr DepName,
                      WorkerRendezvous &Rendezvous)
      : MaterializationUnit(
            Interface({{SelfName, JITSymbolFlags::Exported}}, nullptr)),
        ES(ES), JD(JD), SelfName(std::move(SelfName)),
        DepName(std::move(DepName)), Rendezvous(Rendezvous) {}

  StringRef getName() const override { return "BlockingRecursiveMU"; }

  void materialize(std::unique_ptr<MaterializationResponsibility> R) override {
    Rendezvous.arriveAndWait();

    auto DepSym = ES.lookup({&JD}, DepName);
    if (!DepSym) {
      R->failMaterialization();
      consumeError(DepSym.takeError());
      return;
    }

    cantFail(R->notifyResolved(
        {{SelfName, {DepSym->getAddress(), JITSymbolFlags::Exported}}}));
    cantFail(R->notifyEmitted({}));
  }

  void discard(const JITDylib &, const SymbolStringPtr &) override {}

private:
  ExecutionSession &ES;
  JITDylib &JD;
  SymbolStringPtr SelfName;
  SymbolStringPtr DepName;
  WorkerRendezvous &Rendezvous;
};

} // namespace

TEST(OrcLegacyStarvationTest, DeadlockOnRecursiveLookup) {
  constexpr size_t PoolSize = 2;

  auto Dispatcher = std::make_unique<DynamicThreadPoolTaskDispatcher>(PoolSize);
  auto EPC = std::make_unique<UnsupportedExecutorProcessControl>(
      nullptr, std::move(Dispatcher));
  // Intentionally leaked: endSession() / ~ExecutionSession() would hang joining
  // the starved worker threads blocked inside ES.lookup().
  auto *ES = new ExecutionSession(std::move(EPC));
  auto &JD = ES->createBareJITDylib("main");

  auto Top0 = ES->intern("top_0");
  auto Top1 = ES->intern("top_1");
  auto Dep0 = ES->intern("dep_0");
  auto Dep1 = ES->intern("dep_1");

  WorkerRendezvous Rendezvous(PoolSize);

  cantFail(
      JD.define(std::make_unique<AutoResolveMU>(Dep0, ExecutorAddr(0x1000))));
  cantFail(
      JD.define(std::make_unique<AutoResolveMU>(Dep1, ExecutorAddr(0x2000))));
  cantFail(JD.define(
      std::make_unique<BlockingRecursiveMU>(*ES, JD, Top0, Dep0, Rendezvous)));
  cantFail(JD.define(
      std::make_unique<BlockingRecursiveMU>(*ES, JD, Top1, Dep1, Rendezvous)));

  std::mutex M;
  std::condition_variable CV;
  size_t Completed = 0;

  auto OnDone = [&](Expected<SymbolMap> Res) {
    if (!Res)
      consumeError(Res.takeError());
    {
      std::lock_guard<std::mutex> Lock(M);
      ++Completed;
    }
    CV.notify_one();
  };

  for (const auto &Sym : {Top0, Top1})
    ES->lookup(LookupKind::Static, makeJITDylibSearchOrder(&JD),
               SymbolLookupSet({Sym}), SymbolState::Ready, OnDone,
               NoDependenciesToRegister);

  std::unique_lock<std::mutex> Lock(M);
  bool Finished = CV.wait_for(Lock, std::chrono::milliseconds(500),
                              [&] { return Completed == PoolSize; });

  EXPECT_EQ(Rendezvous.arrived(), PoolSize);
  EXPECT_FALSE(Finished) << "Expected thread-pool starvation deadlock";
}

#endif // LLVM_ENABLE_THREADS
