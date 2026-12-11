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

#include <filesystem>
#include <memory>

#include "core/param/param.h"
#include "core/scheduler.h"
#include "core/simulation.h"
#include "core/visualization/standalone/standalone_exporter.h"

namespace bdm {

// -----------------------------------------------------------------------------
StandaloneAdaptor::StandaloneAdaptor() = default;

// -----------------------------------------------------------------------------
StandaloneAdaptor::~StandaloneAdaptor() = default;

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
    exporter_ = std::make_unique<StandaloneExporter>(sim->GetOutputDir());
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
