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

#include "core/visualization/standalone/standalone_exporter.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <typeinfo>
#include <unordered_map>
#include <vector>

// ROOT's dictionary: agent classes by name, and data member offsets.
#include "TClass.h"
#include "TDataMember.h"
#include "TRealData.h"

#include "core/agent/agent.h"
#include "core/agent/agent_uid.h"
#include "core/diffusion/diffusion_grid.h"
#include "core/param/param.h"
#include "core/resource_manager.h"
#include "core/simulation.h"
#include "core/util/jit.h"  // FindClassSlow
#include "core/util/log.h"
#include "core/util/string.h"
#include "core/util/thread_info.h"

namespace bdm {

namespace {

/// The class of agent type `name` in ROOT's dictionary. Stops the simulation
/// if there is none, or several in different namespaces.
TClass* FindAgentClass(const std::string& name) {
  auto classes = FindClassSlow(name);
  if (classes.empty()) {
    Log::Fatal("StandaloneExporter",
               Concat("Could not find the agent class '", name,
                      "' listed in visualize_agents."));
  } else if (classes.size() > 1) {
    std::stringstream list;
    for (auto* c : classes) {
      list << c->GetName() << "\n";
    }
    Log::Fatal(
        "StandaloneExporter",
        Concat("Found several classes named '", name,
               "'. Add the namespace in visualize_agents:\n", list.str()));
  }
  return classes[0];
}

/// Component `c` of a member stored at `addr`, as a double.
template <typename T>
double Get(const char* addr, int c) {
  return static_cast<double>(reinterpret_cast<const T*>(addr)[c]);
}

/// Split `n` items into at most `max_pieces` pieces of `per_piece` items
/// each (the last may be smaller), with no empty piece. Zero items still
/// give one (empty) piece, so that every index file has a piece.
void Partition(uint64_t n, uint64_t max_pieces, uint64_t* pieces,
               uint64_t* per_piece) {
  uint64_t p = std::max<uint64_t>(1, std::min<uint64_t>(max_pieces, n));
  *per_piece = std::max<uint64_t>(1, (n + p - 1) / p);
  *pieces = std::max<uint64_t>(1, (n + *per_piece - 1) / *per_piece);
}

}  // namespace

// -----------------------------------------------------------------------------
StandaloneExporter::StandaloneExporter(const std::string& output_dir)
    : output_dir_(output_dir) {
  auto* param = Simulation::GetActive()->GetParam();
  for (const auto& entry : param->visualize_agents) {
    AgentType type{entry.first, FindAgentClass(entry.first), {}};
    for (const auto& member : entry.second) {
      type.members.push_back(FindMember(type.tclass, member));
    }
    agent_types_.push_back(type);
  }
}

// -----------------------------------------------------------------------------
/// The offset comes from TRealData, which also covers inherited members and
/// adds the offset of the base class. Typedefs such as real_t and Real3 are
/// resolved by GetTrueTypeName().
StandaloneExporter::Member StandaloneExporter::FindMember(
    TClass* tclass, const std::string& name) {
  TRealData* rd = tclass->GetRealData(name.c_str());
  if (!rd || !rd->GetDataMember()) {
    Log::Fatal("StandaloneExporter", Concat("Agent class '", tclass->GetName(),
                                            "' has no data member '", name,
                                            "' (listed in visualize_agents)."));
  }
  std::string type = rd->GetDataMember()->GetTrueTypeName();
  Member m{name, static_cast<std::size_t>(rd->GetThisOffset()), Scalar::kDouble,
           1};

  // MathArray<T, N>, such as Real3: N components.
  const std::string math_array = "bdm::MathArray<";
  std::string scalar = type;
  if (type.rfind(math_array, 0) == 0 && type.back() == '>') {
    auto comma = type.find(',');
    if (comma != std::string::npos) {
      scalar = type.substr(math_array.size(), comma - math_array.size());
      m.components = std::stoi(type.substr(comma + 1));
    }
  }

  static const std::unordered_map<std::string, Scalar> kScalars = {
      {"double", Scalar::kDouble},
      {"float", Scalar::kFloat},
      {"int", Scalar::kInt},
      {"unsigned int", Scalar::kUInt},
      {"long", Scalar::kLong},
      {"long long", Scalar::kLong},
      {"unsigned long", Scalar::kULong},
      {"unsigned long long", Scalar::kULong},
      {"bool", Scalar::kBool},
      {"bdm::AgentUid", Scalar::kAgentUid}};
  auto it = kScalars.find(scalar);
  if (it == kScalars.end() ||
      (m.components > 1 && it->second == Scalar::kAgentUid)) {
    Log::Fatal("StandaloneExporter",
               Concat("Data member '", name, "' of agent class '",
                      tclass->GetName(), "' has type '", type,
                      "', which the standalone exporter cannot write. "
                      "Supported: numbers, bool, AgentUid (written as its "
                      "index) and MathArray of numbers, such as Real3."));
  }
  m.scalar = it->second;
  return m;
}

// -----------------------------------------------------------------------------
StandaloneExporter::~StandaloneExporter() = default;

// -----------------------------------------------------------------------------
void StandaloneExporter::WriteAgents(uint64_t step) {
  if (agent_types_.empty()) {
    return;
  }

  // Sort the agents by exact type in one pass.
  std::unordered_map<TClass*, size_t> index;
  for (size_t t = 0; t < agent_types_.size(); ++t) {
    index[agent_types_[t].tclass] = t;
  }
  std::vector<std::vector<Agent*>> agents(agent_types_.size());
  auto* rm = Simulation::GetActive()->GetResourceManager();
  rm->ForEachAgent([&](Agent* a) {
    auto it = index.find(TClass::GetClass(typeid(*a)));
    if (it != index.end()) {
      agents[it->second].push_back(a);
    }
  });

  for (size_t t = 0; t < agent_types_.size(); ++t) {
    WriteAgentType(agent_types_[t], agents[t], step);
  }
}

// -----------------------------------------------------------------------------
/// Each agent is a VTK_VERTEX cell (type 1), a cell with one point, so the
/// number of points equals the number of cells, the connectivity is
/// [0, 1, ..., n-1], and all per-agent values are PointData.
///
/// The values are first copied into flat arrays; each thread then writes one
/// contiguous slice of them to its own piece file.
void StandaloneExporter::WriteAgentType(const AgentType& type,
                                        const std::vector<Agent*>& agents,
                                        uint64_t step) const {
  const uint64_t n = agents.size();

  std::vector<double> points(3 * n);  // x, y, z per agent
  std::vector<uint64_t> ids(n);
  std::vector<double> diam(n);
  for (uint64_t i = 0; i < n; ++i) {
    const auto& pos = agents[i]->GetPosition();
    points[3 * i] = pos[0];
    points[3 * i + 1] = pos[1];
    points[3 * i + 2] = pos[2];
    ids[i] = agents[i]->GetUid().GetIndex();
    diam[i] = agents[i]->GetDiameter();
  }

  // All agents here are of exactly type.tclass, so the offsets found in the
  // constructor hold for each of them.
  std::vector<std::vector<double>> extra_vals(type.members.size());
  for (size_t f = 0; f < type.members.size(); ++f) {
    const Member& m = type.members[f];
    extra_vals[f].resize(n * m.components);
    for (uint64_t i = 0; i < n; ++i) {
      const char* base = reinterpret_cast<const char*>(agents[i]) + m.offset;
      for (int c = 0; c < m.components; ++c) {
        double v = 0;
        switch (m.scalar) {
          case Scalar::kDouble:
            v = Get<double>(base, c);
            break;
          case Scalar::kFloat:
            v = Get<float>(base, c);
            break;
          case Scalar::kInt:
            v = Get<int>(base, c);
            break;
          case Scalar::kUInt:
            v = Get<unsigned int>(base, c);
            break;
          case Scalar::kLong:
            v = Get<int64_t>(base, c);
            break;
          case Scalar::kULong:
            v = Get<uint64_t>(base, c);
            break;
          case Scalar::kBool:
            v = Get<bool>(base, c);
            break;
          case Scalar::kAgentUid:
            v = reinterpret_cast<const AgentUid*>(base)->GetIndex();
            break;
        }
        extra_vals[f][i * m.components + c] = v;
      }
    }
  }

  uint64_t num_pieces, per_piece;
  Partition(n, ThreadInfo::GetInstance()->GetMaxThreads(), &num_pieces,
            &per_piece);
  const std::string prefix = Concat(type.name, "-", step);

#pragma omp parallel for schedule(static, 1)
  for (uint64_t p = 0; p < num_pieces; ++p) {
    uint64_t begin = p * per_piece;
    uint64_t count = std::min<uint64_t>(per_piece, n - begin);

    std::ofstream vtu(Concat(output_dir_, "/", prefix, "_", p, ".vtu"),
                      std::ios::binary);

    vtu << "<?xml version=\"1.0\"?>\n";
    vtu << "<VTKFile type=\"UnstructuredGrid\" version=\"0.1\""
           " byte_order=\"LittleEndian\" header_type=\"UInt32\">\n";
    vtu << "  <UnstructuredGrid>\n";
    vtu << "    <Piece NumberOfPoints=\"" << count << "\" NumberOfCells=\""
        << count << "\">\n";
    vtu << "      <PointData>\n";

    // All offsets must be known before the XML is written, so each array is
    // first recorded as (tag, size, data). An offset is the position of the
    // array's 4-byte length in the appended block; its data follows it.
    struct ArrayMeta {
      std::string tag;
      uint32_t nbytes;
      const char* data;
    };
    std::vector<ArrayMeta> metas;
    uint32_t offset = 0;

    auto append_array = [&](const std::string& atype, const std::string& name,
                            int components, const void* buf, uint64_t elems,
                            size_t elem_size) {
      uint32_t bytes = static_cast<uint32_t>(elems * components * elem_size);
      std::ostringstream tag;
      tag << "        <DataArray type=\"" << atype << "\"";
      if (!name.empty()) {
        tag << " Name=\"" << name << "\"";
      }
      tag << " NumberOfComponents=\"" << components
          << "\" format=\"appended\" offset=\"" << offset << "\"/>\n";
      metas.push_back({tag.str(), bytes, reinterpret_cast<const char*>(buf)});
      offset += 4 + bytes;
    };

    append_array("UInt64", "Cell_ID", 1, ids.data() + begin, count,
                 sizeof(uint64_t));
    append_array("Float64", "Diameter", 1, diam.data() + begin, count,
                 sizeof(double));
    for (size_t f = 0; f < type.members.size(); ++f) {
      const int nc = type.members[f].components;
      append_array("Float64", type.members[f].name, nc,
                   extra_vals[f].data() + begin * nc, count, sizeof(double));
    }
    for (auto& m : metas) {
      vtu << m.tag;
    }
    vtu << "      </PointData>\n";
    size_t written = metas.size();

    vtu << "      <Points>\n";
    append_array("Float64", "", 3, points.data() + 3 * begin, count,
                 sizeof(double));
    vtu << metas.back().tag;
    vtu << "      </Points>\n";

    std::vector<int32_t> conn(count), offs(count);
    std::vector<uint8_t> types(count, 1);  // VTK_VERTEX
    for (uint64_t i = 0; i < count; ++i) {
      conn[i] = static_cast<int32_t>(i);
      offs[i] = static_cast<int32_t>(i + 1);
    }
    vtu << "      <Cells>\n";
    append_array("Int32", "connectivity", 1, conn.data(), count,
                 sizeof(int32_t));
    append_array("Int32", "offsets", 1, offs.data(), count, sizeof(int32_t));
    append_array("UInt8", "types", 1, types.data(), count, sizeof(uint8_t));
    for (size_t i = written + 1; i < metas.size(); ++i) {
      vtu << metas[i].tag;
    }
    vtu << "      </Cells>\n";
    vtu << "    </Piece>\n";
    vtu << "  </UnstructuredGrid>\n";

    // Offsets count from the character right after the "_" marker.
    vtu << "  <AppendedData encoding=\"raw\">\n_";
    for (auto& m : metas) {
      uint32_t sz = m.nbytes;
      vtu.write(reinterpret_cast<const char*>(&sz), sizeof(uint32_t));
      vtu.write(m.data, sz);
    }
    vtu << "\n  </AppendedData>\n</VTKFile>\n";
  }

  WriteAgentsIndex(type, prefix, num_pieces);
}

// -----------------------------------------------------------------------------
/// The index lists the arrays of the pieces, so that a reader knows the
/// fields without opening every piece, and the piece files.
void StandaloneExporter::WriteAgentsIndex(const AgentType& type,
                                          const std::string& prefix,
                                          uint64_t pieces) const {
  std::ofstream pvtu(Concat(output_dir_, "/", prefix, ".pvtu"));

  pvtu << "<?xml version=\"1.0\"?>\n";
  pvtu << "<VTKFile type=\"PUnstructuredGrid\" version=\"0.1\""
          " byte_order=\"LittleEndian\">\n";
  pvtu << "  <PUnstructuredGrid>\n";

  pvtu << "    <PPointData>\n";
  pvtu << "      <PDataArray type=\"UInt64\" Name=\"Cell_ID\""
          " NumberOfComponents=\"1\"/>\n";
  pvtu << "      <PDataArray type=\"Float64\" Name=\"Diameter\""
          " NumberOfComponents=\"1\"/>\n";
  for (const auto& m : type.members) {
    pvtu << "      <PDataArray type=\"Float64\" Name=\"" << m.name
         << "\" NumberOfComponents=\"" << m.components << "\"/>\n";
  }
  pvtu << "    </PPointData>\n";

  pvtu << "    <PPoints>\n";
  pvtu << "      <PDataArray type=\"Float64\" NumberOfComponents=\"3\"/>\n";
  pvtu << "    </PPoints>\n";

  for (uint64_t i = 0; i < pieces; ++i) {
    pvtu << "    <Piece Source=\"" << prefix << "_" << i << ".vtu\"/>\n";
  }

  pvtu << "  </PUnstructuredGrid>\n</VTKFile>\n";
}

// -----------------------------------------------------------------------------
/// Each grid is written as VTK ImageData: Origin at the centre of the first
/// box, Spacing the box length, and an extent covering all box centres, so
/// one VTK point is one diffusion box and no geometry arrays are needed.
///
/// The grid is split into Z slabs, one piece per thread at most. Every piece
/// but the last also includes the first layer of the next one, so that the
/// pieces share their boundary and VTK assembles them without gaps.
void StandaloneExporter::WriteDiffusion(uint64_t step) {
  auto* sim = Simulation::GetActive();
  auto* rm = sim->GetResourceManager();
  auto* param = sim->GetParam();

  for (const auto& vd : param->visualize_diffusion) {
    auto* grid = rm->GetDiffusionGrid(vd.name);
    if (!grid) {
      continue;
    }

    const auto num_boxes = grid->GetNumBoxesArray();  // {nx, ny, nz}
    const auto dims = grid->GetDimensions();  // {xmin,xmax,ymin,ymax,zmin,zmax}
    const auto box = grid->GetBoxLength();

    const size_t nx = static_cast<size_t>(num_boxes[0]);
    const size_t ny = static_cast<size_t>(num_boxes[1]);
    const size_t nz = static_cast<size_t>(num_boxes[2]);

    const double ox = dims[0] + 0.5 * box;
    const double oy = dims[2] + 0.5 * box;
    const double oz = dims[4] + 0.5 * box;

    // The grid stores its values Z-outer, Y-middle, X-inner, so a slab is
    // contiguous and is written straight from the grid's own arrays.
    const real_t* conc = grid->GetAllConcentrations();
    const real_t* grad = grid->GetAllGradients();

    uint64_t num_pieces, boxes_per_piece;
    Partition(nz, ThreadInfo::GetInstance()->GetMaxThreads(), &num_pieces,
              &boxes_per_piece);
    const std::string prefix = Concat(vd.name, "-", step);

    const char* rt = (sizeof(real_t) == 4) ? "Float32" : "Float64";

#pragma omp parallel for schedule(static, 1)
    for (uint64_t p = 0; p < num_pieces; ++p) {
      uint64_t k_begin = p * boxes_per_piece;
      uint64_t k_len = std::min<uint64_t>(boxes_per_piece, nz - k_begin);

      // k_end is the last Z layer of this piece, inclusive.
      uint64_t k_end;
      uint64_t layers;
      if (k_begin + k_len < nz) {
        k_end = k_begin + k_len;
        layers = k_len + 1;
      } else {
        k_end = nz - 1;
        layers = k_len;
      }

      const uint64_t piece_cells =
          static_cast<uint64_t>(nx) * static_cast<uint64_t>(ny) * layers;

      std::ofstream vti(Concat(output_dir_, "/", prefix, "_", p, ".vti"),
                        std::ios::binary);

      vti << "<?xml version=\"1.0\"?>\n";
      vti << "<VTKFile type=\"ImageData\" version=\"0.1\""
             " byte_order=\"LittleEndian\" header_type=\"UInt32\">\n";
      vti << "  <ImageData"
          << " WholeExtent=\"0 " << nx - 1 << " 0 " << ny - 1 << " 0 " << nz - 1
          << "\""
          << " Origin=\"" << ox << " " << oy << " " << oz << "\""
          << " Spacing=\"" << box << " " << box << " " << box << "\">\n";
      vti << "    <Piece Extent=\"0 " << nx - 1 << " 0 " << ny - 1 << " "
          << k_begin << " " << k_end << "\">\n";
      vti << "      <PointData>\n";

      struct ArrayMeta {
        std::string tag;
        uint32_t nbytes;
        const char* data;
      };
      std::vector<ArrayMeta> metas;
      uint32_t offset_bytes = 0;

      auto append_array = [&](const std::string& type, const std::string& aname,
                              int components, const void* buf, size_t elems,
                              size_t elem_size) {
        uint32_t bytes = static_cast<uint32_t>(elems * components * elem_size);
        std::ostringstream tag;
        tag << "        <DataArray type=\"" << type << "\" Name=\"" << aname
            << "\" NumberOfComponents=\"" << components
            << "\" format=\"appended\" offset=\"" << offset_bytes << "\"/>\n";
        metas.push_back({tag.str(), bytes, reinterpret_cast<const char*>(buf)});
        offset_bytes += 4 + bytes;
      };

      const uint64_t data_start = k_begin * static_cast<uint64_t>(nx * ny);
      if (vd.concentration) {
        append_array(rt, "Substance Concentration", 1, &conc[data_start],
                     piece_cells, sizeof(real_t));
      }
      if (vd.gradient) {
        // Three components (gx, gy, gz) per box.
        append_array(rt, "Diffusion Gradient", 3, &grad[data_start * 3],
                     piece_cells, sizeof(real_t));
      }

      for (auto& m : metas) {
        vti << m.tag;
      }
      vti << "      </PointData>\n";
      vti << "    </Piece>\n";
      vti << "  </ImageData>\n";

      vti << "  <AppendedData encoding=\"raw\">\n_";
      for (auto& m : metas) {
        uint32_t sz = m.nbytes;
        vti.write(reinterpret_cast<const char*>(&sz), sizeof(uint32_t));
        vti.write(m.data, sz);
      }
      vti << "\n  </AppendedData>\n</VTKFile>\n";
    }

    WriteDiffusionIndex(prefix, vd.concentration, vd.gradient, nx, ny, nz, ox,
                        oy, oz, box, num_pieces,
                        static_cast<size_t>(boxes_per_piece));
  }
}

// -----------------------------------------------------------------------------
/// The index carries the whole extent, origin and spacing, the arrays, and
/// each piece's Z extent and file.
void StandaloneExporter::WriteDiffusionIndex(
    const std::string& prefix, bool has_concentration, bool has_gradient,
    std::size_t nx, std::size_t ny, std::size_t nz, double ox, double oy,
    double oz, double spacing, uint64_t pieces,
    std::size_t boxes_per_piece) const {
  const char* rt = (sizeof(real_t) == 4) ? "Float32" : "Float64";

  std::ofstream pvti(Concat(output_dir_, "/", prefix, ".pvti"));

  pvti << "<?xml version=\"1.0\"?>\n";
  pvti << "<VTKFile type=\"PImageData\" version=\"0.1\""
          " byte_order=\"LittleEndian\">\n";
  pvti << "  <PImageData"
       << " WholeExtent=\"0 " << nx - 1 << " 0 " << ny - 1 << " 0 " << nz - 1
       << "\""
       << " GhostLevel=\"0\""
       << " Origin=\"" << ox << " " << oy << " " << oz << "\""
       << " Spacing=\"" << spacing << " " << spacing << " " << spacing
       << "\">\n";

  pvti << "    <PPointData>\n";
  if (has_concentration) {
    pvti << "      <PDataArray type=\"" << rt
         << "\" Name=\"Substance Concentration\" NumberOfComponents=\"1\"/>\n";
  }
  if (has_gradient) {
    pvti << "      <PDataArray type=\"" << rt
         << "\" Name=\"Diffusion Gradient\" NumberOfComponents=\"3\"/>\n";
  }
  pvti << "    </PPointData>\n";

  for (uint64_t i = 0; i < pieces; ++i) {
    size_t k0 = static_cast<size_t>(i) * boxes_per_piece;
    size_t k1 = std::min(k0 + boxes_per_piece, nz - 1);  // inclusive
    pvti << "    <Piece"
         << " Extent=\"0 " << nx - 1 << " 0 " << ny - 1 << " " << k0 << " "
         << k1 << "\""
         << " Source=\"" << prefix << "_" << i << ".vti\"/>\n";
  }

  pvti << "  </PImageData>\n</VTKFile>\n";
}

}  // namespace bdm
