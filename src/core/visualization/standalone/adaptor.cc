// -----------------------------------------------------------------------------
//
// Copyright (C) 2021 CERN & University of Surrey for the benefit of the
// BioDynaMo collaboration. All Rights Reserved.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
//
// See the LICENSE file distributed with this work for details.
// See the NOTICE file distributed with this work for additional information
// regarding copyright ownership.
//
// -----------------------------------------------------------------------------

#include "core/visualization/standalone/adaptor.h"

#include <filesystem>  // std::filesystem::create_directories (C++17)
#include <string>

#include "core/param/param.h"  // export_visualization, visualization_interval
#include "core/scheduler.h"    // GetSimulatedSteps()
#include "core/simulation.h"   // Simulation::GetActive(), GetOutputDir()
#include "core/visualization/standalone/standalone_exporter.h"

namespace bdm {

// -----------------------------------------------------------------------------
/// ROOT plugin entry point.  TPluginManager resolves "Factory" by name via
/// cling and calls it to obtain a heap-allocated adaptor instance.  The
/// returned pointer is owned by the caller (VisualizationAdaptor::Create).
StandaloneAdaptor* StandaloneAdaptor::Factory() {
  return new StandaloneAdaptor();
}

// -----------------------------------------------------------------------------
StandaloneAdaptor::StandaloneAdaptor() = default;

// -----------------------------------------------------------------------------
/// Deletes the exporter, which flushes and closes any open file streams.
StandaloneAdaptor::~StandaloneAdaptor() { delete exporter_; }

// -----------------------------------------------------------------------------
/// Called by VisualizationOp every simulation step. Like the ParaView adaptor,
/// it writes to the simulation's output directory, only when
/// export_visualization is set and the step is a multiple of
/// visualization_interval, and names the files after the simulation step.
///
/// The exporter is created on the first call, not in the constructor, because
/// it looks up the agent classes listed in the parameters of the active
/// simulation.
void StandaloneAdaptor::Visualize() {
  auto* sim = Simulation::GetActive();
  auto* param = sim->GetParam();

  if (!initialized_) {
    std::filesystem::create_directories(sim->GetOutputDir());
    exporter_ = new StandaloneExporter(sim->GetOutputDir());
    initialized_ = true;
  }

  uint64_t total_steps = sim->GetScheduler()->GetSimulatedSteps();
  if (param->export_visualization &&
      (total_steps % param->visualization_interval == 0)) {
    exporter_->WriteAgents(total_steps);
    exporter_->WriteDiffusion(total_steps);
  }
}

}  // namespace bdm
