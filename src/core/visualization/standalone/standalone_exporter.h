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
//
// StandaloneExporter writes VTK XML visualization files with the C++ standard
// library only: no VTK, no ParaView.
//
// Files are written to the simulation's output directory and named as the
// ParaView adaptor names them, for each exported simulation step <step>:
//
//   Agents, one set per type listed in visualize_agents:
//     <Type>-<step>.pvtu    index
//     <Type>-<step>_<p>.vtu piece p (UnstructuredGrid)
//   Diffusion, one set per grid listed in visualize_diffusion:
//     <Name>-<step>.pvti    index
//     <Name>-<step>_<p>.vti piece p (ImageData, one Z slab)
//
// Pieces use the "appended raw" layout: an XML header declares each array and
// its byte offset, and a binary AppendedData block holds the arrays, each
// preceded by its length as a 4-byte UInt32. Pieces are written in parallel,
// one per thread at most; index files are written after them.
//
// -----------------------------------------------------------------------------

#ifndef CORE_VISUALIZATION_STANDALONE_STANDALONE_EXPORTER_H_
#define CORE_VISUALIZATION_STANDALONE_STANDALONE_EXPORTER_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class TClass;

namespace bdm {

class Agent;

/// Writes VTK XML visualization files without linking against VTK or ParaView.
///
/// One instance is owned by StandaloneAdaptor for the lifetime of the
/// simulation. WriteAgents() and WriteDiffusion() are called once per
/// exported simulation step.
class StandaloneExporter {
 public:
  /// @param output_dir Directory where all files are written. It must exist
  ///                   before the first Write call.
  /// Looks up the class of every agent type listed in
  /// Param::visualize_agents and the offset and type of each data member
  /// listed for it. Stops the simulation if a class or member is not found,
  /// or a member has a type that cannot be exported.
  explicit StandaloneExporter(const std::string& output_dir);
  ~StandaloneExporter();

  /// Export the agents of each type listed in Param::visualize_agents, for
  /// simulation step `step`. Only agents of exactly that type are exported,
  /// as in the ParaView adaptor.
  ///
  /// Per agent: position, Cell_ID (the index of its AgentUid), Diameter, and
  /// the data members listed for its type, read through ROOT's dictionary.
  void WriteAgents(uint64_t step);

  /// Export each diffusion grid listed in Param::visualize_diffusion, for
  /// simulation step `step`, with its concentration and/or gradient as
  /// PointData at the box centres.
  void WriteDiffusion(uint64_t step);

 private:
  /// How a data member is stored.
  enum class Scalar {
    kDouble,
    kFloat,
    kInt,
    kUInt,
    kLong,
    kULong,
    kBool,
    kAgentUid
  };

  /// A data member to export, found once in ROOT's dictionary.
  struct Member {
    std::string name;
    std::size_t offset;  ///< from the start of the agent
    Scalar scalar;       ///< type of each component
    int components;      ///< 1, or N for a MathArray<T, N> such as Real3
  };

  /// An agent type from Param::visualize_agents.
  struct AgentType {
    std::string name;             ///< as listed, used in file names
    TClass* tclass;               ///< its class in ROOT's dictionary
    std::vector<Member> members;  ///< extra data members to export
  };

  /// Find data member `name` of `tclass`, including inherited ones.
  static Member FindMember(TClass* tclass, const std::string& name);

  /// Directory where all files are written.
  std::string output_dir_;

  /// The agent types to export, looked up once in the constructor.
  std::vector<AgentType> agent_types_;

  /// Write the pieces and the index of one agent type.
  void WriteAgentType(const AgentType& type, const std::vector<Agent*>& agents,
                      uint64_t step) const;

  /// Write the index file of one agent type (<prefix>.pvtu).
  void WriteAgentsIndex(const AgentType& type, const std::string& prefix,
                        uint64_t pieces) const;

  /// Write the index file of one diffusion grid (<prefix>.pvti).
  void WriteDiffusionIndex(const std::string& prefix, bool has_concentration,
                           bool has_gradient, std::size_t nx, std::size_t ny,
                           std::size_t nz, double ox, double oy, double oz,
                           double spacing, uint64_t pieces,
                           std::size_t boxes_per_piece) const;
};

}  // namespace bdm

#endif  // CORE_VISUALIZATION_STANDALONE_STANDALONE_EXPORTER_H_
