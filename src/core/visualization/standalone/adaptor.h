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

#ifndef CORE_VISUALIZATION_STANDALONE_ADAPTOR_H_
#define CORE_VISUALIZATION_STANDALONE_ADAPTOR_H_

#include <memory>

#include "core/util/root.h"
#include "core/visualization/visualization_adaptor.h"

namespace bdm {

class StandaloneExporter;

/// Visualization adaptor that exports VTK XML files without VTK or ParaView,
/// through StandaloneExporter. Like ParaviewAdaptor, it is built into
/// libVisualizationAdaptor and loaded through ROOT's plugin manager
/// (etc/plugins/VisualizationAdaptor/P000_StandaloneAdaptor.C). Select it
/// with
///
///     [visualization]
///     adaptor = "standalone"
class StandaloneAdaptor : public VisualizationAdaptor {
 public:
  StandaloneAdaptor();
  ~StandaloneAdaptor() override;

  /// Called every simulation step by VisualizationOp. Writes the agents and
  /// diffusion grids when export_visualization is set and the step is a
  /// multiple of visualization_interval.
  void Visualize() override;

 private:
  bool initialized_ = false;
  std::unique_ptr<StandaloneExporter> exporter_;

  BDM_CLASS_DEF_NV(StandaloneAdaptor, 1);
};

}  // namespace bdm

#endif  // CORE_VISUALIZATION_STANDALONE_ADAPTOR_H_
