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
#ifdef USE_STANDALONE_VISUALIZATION

#include <gtest/gtest.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <typeinfo>
#include <vector>

#include "core/agent/cell.h"
#include "core/environment/environment.h"
#include "core/model_initializer.h"
#include "core/param/param.h"
#include "core/resource_manager.h"
#include "core/scheduler.h"
#include "core/simulation.h"
#include "core/util/io.h"
#include "core/util/string.h"
#include "core/visualization/standalone/adaptor.h"
#include "core/visualization/standalone/standalone_exporter.h"
#include "core/visualization/visualization_adaptor.h"
#include "unit/core/visualization/standalone/standalone_exporter_test.h"
#include "unit/test_util/test_util.h"

namespace bdm {

using standalone_exporter_test_internal::StandaloneTestCell;

namespace {

// Empties the simulation's output directory, where the exporter writes,
// removing files left by a previous run of the same test.
std::string FreshOutputDir(Simulation* sim) {
  std::filesystem::remove_all(sim->GetOutputDir());
  std::filesystem::create_directories(sim->GetOutputDir());
  return sim->GetOutputDir();
}

// Counts regular files in `dir` whose name starts with `prefix`.
std::size_t CountFilesWithPrefix(const std::string& dir,
                                 const std::string& prefix) {
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().filename().string().rfind(prefix, 0) == 0) {
      count++;
    }
  }
  return count;
}

// Counts the .pvtu index files in `dir`: one per agent type and exported
// step, however many piece files each has.
std::size_t CountPvtuFiles(const std::string& dir) {
  std::size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().extension() == ".pvtu") {
      count++;
    }
  }
  return count;
}

std::string ReadFile(const std::string& path) {
  std::ifstream ifs(path);
  std::ostringstream ss;
  ss << ifs.rdbuf();
  return ss.str();
}

// Reads the Float64 data array `name` of the single-piece file `path`.
std::vector<double> ReadFloat64Array(const std::string& path,
                                     const std::string& name) {
  std::string content = ReadFile(path);
  std::smatch m;
  std::regex re("Name=\"" + name + "\"[^>]*offset=\"(\\d+)\"");
  if (!std::regex_search(content, m, re)) {
    return {};
  }
  size_t start = content.find("<AppendedData encoding=\"raw\">\n_");
  if (start == std::string::npos) {
    return {};
  }
  start += std::string("<AppendedData encoding=\"raw\">\n_").size() +
           std::stoul(m[1].str());
  uint32_t bytes;
  std::memcpy(&bytes, content.data() + start, sizeof(bytes));
  std::vector<double> values(bytes / sizeof(double));
  std::memcpy(values.data(), content.data() + start + sizeof(bytes), bytes);
  return values;
}

// Sums the `NumberOfPoints="N"` attribute across every *.vtu piece file
// whose name starts with `prefix` inside `dir`.
std::size_t SumNumberOfPoints(const std::string& dir,
                              const std::string& prefix) {
  std::size_t total = 0;
  std::regex re("NumberOfPoints=\"(\\d+)\"");
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind(prefix, 0) != 0) {
      continue;
    }
    std::smatch m;
    std::string content = ReadFile(entry.path().string());
    if (std::regex_search(content, m, re)) {
      total += std::stoul(m[1].str());
    }
  }
  return total;
}

}  // namespace

// -----------------------------------------------------------------------------
/// All other tests in this file construct StandaloneExporter/StandaloneAdaptor
/// directly, bypassing the mechanism a real bdm.toml-configured simulation
/// actually uses: VisualizationAdaptor::Create("standalone") resolves a ROOT
/// TPluginManager handler, dlopen()s libVisualizationAdaptor.so and
/// constructs a StandaloneAdaptor. This test exercises that path instead, the
/// same way VisualizationAdaptorDeathTest.MissingParaviewHandler in
/// paraview/adaptor_test.cc exercises it for the ParaView adaptor.
/// Run in a fresh process: VisualizationAdaptor::Create() caches the loaded
/// handler in a process-lifetime static map, so a clean process is needed to
/// observe the handler being resolved for the first time.
TEST(VisualizationAdaptorDeathTest, CreateStandaloneHandler) {
  ASSERT_EXIT(
      {
        Param* param = nullptr;
        Simulation sim(TEST_NAME, [&](Param* p) { param = p; });
        param->export_visualization = true;

        std::unique_ptr<VisualizationAdaptor> adaptor(
            VisualizationAdaptor::Create("standalone"));
        bool ok =
            adaptor != nullptr && typeid(*adaptor) == typeid(StandaloneAdaptor);
        std::exit(ok ? 0 : 1);
      },
      ::testing::ExitedWithCode(0), "");
}

// -----------------------------------------------------------------------------
TEST(StandaloneExporterTest, WriteAgentsCreatesExpectedFiles) {
  Simulation sim(TEST_NAME,
                 [](Param* param) { param->visualize_agents["Cell"] = {}; });
  std::string out_dir = FreshOutputDir(&sim);
  auto* rm = sim.GetResourceManager();

  rm->AddAgent(new Cell({0, 0, 0}));
  rm->AddAgent(new Cell({1, 2, 3}));
  rm->AddAgent(new Cell({-5, 5, 0.9}));

  StandaloneExporter exporter(out_dir);
  exporter.WriteAgents(0);

  std::size_t pieces = CountFilesWithPrefix(out_dir, "Cell-0_");
  EXPECT_GT(pieces, 0u);
  EXPECT_TRUE(FileExists(Concat(out_dir, "/Cell-0.pvtu")));

  // One <Piece Source=.../> line per on-disk piece file.
  std::string pvtu = ReadFile(Concat(out_dir, "/Cell-0.pvtu"));
  std::size_t piece_refs = 0;
  std::string::size_type pos = 0;
  while ((pos = pvtu.find("<Piece Source=", pos)) != std::string::npos) {
    piece_refs++;
    pos += 1;
  }
  EXPECT_EQ(pieces, piece_refs);

  // All three agents must show up across the piece files, however many
  // OpenMP threads happened to split the work.
  EXPECT_EQ(3u, SumNumberOfPoints(out_dir, "Cell-0_"));
}

// -----------------------------------------------------------------------------
TEST(StandaloneExporterTest, WriteAgentsExportsAdditionalDataMembers) {
  // The members to export come from Param::visualize_agents, as they would
  // from a [[visualize_agent]] block in bdm.toml or bdm.json.
  Simulation sim(TEST_NAME, [](Param* param) {
    param->visualize_agents["StandaloneTestCell"] = {"extra_field_"};
  });
  std::string out_dir = FreshOutputDir(&sim);
  auto* rm = sim.GetResourceManager();

  auto* cell = new StandaloneTestCell();
  cell->SetPosition({0, 0, 0});
  cell->extra_field_ = 42;
  rm->AddAgent(cell);

  StandaloneExporter exporter(out_dir);

  exporter.WriteAgents(0);

  EXPECT_TRUE(FileExists(Concat(out_dir, "/StandaloneTestCell-0.pvtu")));
  std::string pvtu = ReadFile(Concat(out_dir, "/StandaloneTestCell-0.pvtu"));
  EXPECT_NE(std::string::npos, pvtu.find("Name=\"extra_field_\""));

  bool found_in_piece = false;
  for (const auto& entry : std::filesystem::directory_iterator(out_dir)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind("StandaloneTestCell-0_", 0) == 0 &&
        ReadFile(entry.path().string()).find("Name=\"extra_field_\"") !=
            std::string::npos) {
      found_in_piece = true;
    }
  }
  EXPECT_TRUE(found_in_piece);
}

// -----------------------------------------------------------------------------
/// Members are read at the offsets ROOT's dictionary gives, including
/// inherited ones (density_ is declared in Cell), Real3 as three components
/// and AgentUid as its index.
TEST(StandaloneExporterTest, WriteAgentsReadsMemberValues) {
  Simulation sim(TEST_NAME, [](Param* param) {
    param->visualize_agents["StandaloneTestCell"] = {
        "extra_field_", "density_", "extra_vector_", "extra_uid_"};
  });
  std::string out_dir = FreshOutputDir(&sim);
  auto* rm = sim.GetResourceManager();

  auto* cell = new StandaloneTestCell();
  cell->SetPosition({0, 0, 0});
  cell->SetDensity(2.5);
  cell->extra_field_ = 42;
  cell->extra_vector_ = {1.5, -2, 3};
  cell->extra_uid_ = AgentUid(17);
  rm->AddAgent(cell);

  StandaloneExporter exporter(out_dir);
  exporter.WriteAgents(0);

  std::string piece = Concat(out_dir, "/StandaloneTestCell-0_0.vtu");
  EXPECT_EQ(std::vector<double>{42}, ReadFloat64Array(piece, "extra_field_"));
  EXPECT_EQ(std::vector<double>{2.5}, ReadFloat64Array(piece, "density_"));
  EXPECT_EQ((std::vector<double>{1.5, -2, 3}),
            ReadFloat64Array(piece, "extra_vector_"));
  EXPECT_EQ(std::vector<double>{17}, ReadFloat64Array(piece, "extra_uid_"));

  std::string pvtu = ReadFile(Concat(out_dir, "/StandaloneTestCell-0.pvtu"));
  EXPECT_NE(std::string::npos,
            pvtu.find("Name=\"extra_vector_\" NumberOfComponents=\"3\""));
}

// -----------------------------------------------------------------------------
/// A listed member that does not exist, or whose type cannot be written,
/// stops the simulation with a message instead of exporting zeros.
TEST(StandaloneExporterDeathTest, StopsOnMissingOrUnsupportedMember) {
  const std::string name = TEST_NAME;
  auto run = [&](const std::string& member) {
    Simulation sim(name, [&](Param* param) {
      param->visualize_agents["StandaloneTestCell"] = {member};
    });
    StandaloneExporter exporter(sim.GetOutputDir());
  };
  EXPECT_DEATH(run("no_such_member_"), "has no data member 'no_such_member_'");
  EXPECT_DEATH(run("unsupported_"), "cannot write");
}

// -----------------------------------------------------------------------------
/// As in the ParaView adaptor, each listed type gets its own files with only
/// the agents of exactly that type, and agents of other types are skipped.
TEST(StandaloneExporterTest, WriteAgentsWritesOneSetPerType) {
  Simulation sim(TEST_NAME, [](Param* param) {
    param->visualize_agents["Cell"] = {};
    param->visualize_agents["StandaloneTestCell"] = {"extra_field_"};
  });
  std::string out_dir = FreshOutputDir(&sim);
  auto* rm = sim.GetResourceManager();

  rm->AddAgent(new Cell({0, 0, 0}));
  rm->AddAgent(new Cell({1, 0, 0}));
  auto* cell = new StandaloneTestCell();
  cell->SetPosition({2, 0, 0});
  rm->AddAgent(cell);

  StandaloneExporter exporter(out_dir);
  exporter.WriteAgents(7);

  EXPECT_EQ(2u, CountPvtuFiles(out_dir));
  EXPECT_EQ(2u, SumNumberOfPoints(out_dir, "Cell-7_"));
  EXPECT_EQ(1u, SumNumberOfPoints(out_dir, "StandaloneTestCell-7_"));
  EXPECT_EQ(std::string::npos,
            ReadFile(Concat(out_dir, "/Cell-7.pvtu")).find("extra_field_"));
}

// -----------------------------------------------------------------------------
TEST(StandaloneExporterTest, WriteDiffusionCreatesExpectedFiles) {
  // Param is only mutable through the pointer the Simulation constructor
  // hands to this callback; GetParam() returns a const Param* afterwards.
  auto set_param = [](auto* param) {
    param->bound_space = Param::BoundSpaceMode::kClosed;
    param->min_bound = -100;
    param->max_bound = 100;

    Param::VisualizeDiffusion vd;
    vd.name = "Na";
    vd.concentration = true;
    vd.gradient = true;
    param->visualize_diffusion.push_back(vd);
  };
  Simulation sim(TEST_NAME, set_param);
  // DiffusionGrid::Initialize() reads its bounds from the environment, which
  // only has a valid world box after at least one Update() call.
  sim.GetEnvironment()->Update();
  std::string out_dir = FreshOutputDir(&sim);
  auto* rm = sim.GetResourceManager();

  enum Substances { kNa };
  ModelInitializer::DefineSubstance(kNa, "Na", 0.05, 0, 5);
  rm->GetDiffusionGrid(kNa)->Initialize();

  StandaloneExporter exporter(out_dir);
  exporter.WriteDiffusion(0);

  std::size_t pieces = CountFilesWithPrefix(out_dir, "Na-0_");
  EXPECT_GT(pieces, 0u);
  EXPECT_TRUE(FileExists(Concat(out_dir, "/Na-0.pvti")));

  std::string pvti = ReadFile(Concat(out_dir, "/Na-0.pvti"));
  EXPECT_NE(std::string::npos, pvti.find("Concentration"));
  EXPECT_NE(std::string::npos, pvti.find("Gradient"));
}

// -----------------------------------------------------------------------------
/// Exercises StandaloneAdaptor::Visualize()'s two gates: param->
/// export_visualization must be on, and the current step must be a multiple
/// of param->visualization_interval. The scheduler is stepped with
/// export_visualization off so VisualizationOp's own plugin-loading path is
/// never triggered; only this test's own StandaloneAdaptor instance writes.
TEST(StandaloneAdaptorTest, VisualizeHonorsExportGate) {
  // Capture the mutable Param* the constructor hands to this callback;
  // GetParam() returns a const Param* once the Simulation is built, but
  // this test needs to flip export_visualization and visualization_interval
  // partway through.
  Param* param = nullptr;
  Simulation sim(TEST_NAME, [&](Param* p) {
    param = p;
    param->export_visualization = false;
    param->visualize_agents["Cell"] = {};
  });
  std::string out_dir = FreshOutputDir(&sim);
  auto* rm = sim.GetResourceManager();
  rm->AddAgent(new Cell({0, 0, 0}));

  StandaloneAdaptor adaptor;
  adaptor.Visualize();  // lazy-init only; export disabled -> no write
  EXPECT_TRUE(std::filesystem::exists(out_dir));
  EXPECT_EQ(0u, CountPvtuFiles(out_dir));

  sim.GetScheduler()->Simulate(1);  // GetSimulatedSteps() -> 1
  sim.GetScheduler()->Simulate(1);  // GetSimulatedSteps() -> 2

  param->export_visualization = true;
  param->visualization_interval = 2;

  adaptor.Visualize();  // step 2, 2 % 2 == 0 -> writes
  EXPECT_EQ(1u, CountPvtuFiles(out_dir));
  EXPECT_TRUE(FileExists(Concat(out_dir, "/Cell-2.pvtu")));

  sim.GetScheduler()->Simulate(1);  // -> 3
  adaptor.Visualize();              // 3 % 2 != 0 -> no write
  EXPECT_EQ(1u, CountPvtuFiles(out_dir));

  sim.GetScheduler()->Simulate(1);  // -> 4
  adaptor.Visualize();              // 4 % 2 == 0 -> writes
  EXPECT_EQ(2u, CountPvtuFiles(out_dir));
  EXPECT_TRUE(FileExists(Concat(out_dir, "/Cell-4.pvtu")));
}

}  // namespace bdm

#endif  // USE_STANDALONE_VISUALIZATION
