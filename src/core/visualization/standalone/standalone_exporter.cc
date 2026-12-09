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
#include <set>
#include <sstream>
#include <vector>

// ROOT reflection — used only by ReadScalarMember to locate data member
// offsets at runtime without a compile-time dependency on user agent types.
#include "TClass.h"
#include "TDataMember.h"

#include "core/agent/agent.h"  // Agent base class, GetPosition(), GetUid()
#include "core/diffusion/diffusion_grid.h"  // DiffusionGrid, GetAllConcentrations()
#include "core/param/param.h"               // Param::VisualizeDiffusion
#include "core/resource_manager.h"  // ForEachAgent(), GetDiffusionGrid()
#include "core/simulation.h"        // Simulation::GetActive()
#include "core/util/thread_info.h"  // GetMaxThreads()

namespace bdm {

// Forward declaration — defined later in this translation unit.
static bool ReadScalarMember(const Agent* agent, const std::string& name,
                             double* out);

// -----------------------------------------------------------------------------
/// Data members to export for every agent, from Param::visualize_agents
/// (the additional_data_members of each [[visualize_agent]] block, whether
/// set in bdm.toml, bdm.json or in code). The sets of all listed agent types
/// are merged, in sorted order, because all agents are written to one file.
static std::vector<std::string> AdditionalMembers(const Param* param) {
  std::set<std::string> names;
  for (const auto& entry : param->visualize_agents) {
    names.insert(entry.second.begin(), entry.second.end());
  }
  return {names.begin(), names.end()};
}

// -----------------------------------------------------------------------------
StandaloneExporter::StandaloneExporter(const std::string& output_dir)
    : output_dir_(output_dir),
      extra_members_(AdditionalMembers(Simulation::GetActive()->GetParam())) {}

// -----------------------------------------------------------------------------
StandaloneExporter::~StandaloneExporter() = default;

// -----------------------------------------------------------------------------
/// Export all agents for the current simulation step.
///
/// Each agent is represented as a VTK_VERTEX cell (type 1): a degenerate
/// zero-dimensional cell with exactly one node.  This means
///   NumberOfPoints == NumberOfCells
/// and the connectivity array is the trivial identity [0, 1, 2, …, n-1].
///
/// All per-agent attributes are stored as PointData because VTK_VERTEX cells
/// collapse point and cell concepts — each "cell" is a single labelled point.
///
/// Fields exported:
///   Cell_ID   — always (unique 64-bit identifier)
///   Diameter  — always (fundamental geometry)
///   <extra>   — the members listed in Param::visualize_agents (cached in
///               extra_members_).
///   Mass, Volume, TractionForce are NOT exported by default; users who need
///   them can list "mass_", "volume_" etc. in additional_data_members.
///
/// The agent list is partitioned into equal-sized slices; each OpenMP thread
/// writes exactly one .vtu piece file.  All data arrays are pre-extracted into
/// flat contiguous vectors before the parallel loop so each thread works on
/// read-only slices — no mutexes needed.
///
/// step_ is NOT incremented here.  WriteDiffusionStep() increments it after
/// writing diffusion files so both file families share the same suffix N.
void StandaloneExporter::WriteStep() {
  auto* sim = Simulation::GetActive();
  auto* rm = sim->GetResourceManager();

  // ── Collect per-agent data into flat arrays ──────────────────────────────
  //
  // Flat vectors (not vector-of-structs) allow each parallel thread to slice
  // out its range with a single pointer arithmetic operation.
  std::vector<Agent*> agents;
  std::vector<double> points;  // interleaved x,y,z for all agents
  std::vector<uint64_t> ids;   // unique agent identifier (UID index)

  rm->ForEachAgent([&](Agent* a) {
    agents.push_back(a);
    const auto& pos = a->GetPosition();
    points.push_back(pos[0]);
    points.push_back(pos[1]);
    points.push_back(pos[2]);
    ids.push_back(a->GetUid().GetIndex());
  });

  const size_t n = ids.size();

  // ── Extract Diameter ──────────────────────────────────────────────────────
  std::vector<double> diam(n);
  for (size_t i = 0; i < n; ++i)
    diam[i] = agents[i]->GetDiameter();

  // ── Read user-defined extra scalar fields via ROOT reflection ─────────────
  //
  // extra_members_ was read from Param once in the constructor.
  // ReadScalarMember uses TDataMember::GetOffset() to
  // locate each field in the actual derived type at runtime.
  std::vector<std::vector<double>> extra_vals(extra_members_.size());
  for (size_t f = 0; f < extra_members_.size(); ++f) {
    extra_vals[f].resize(n);
    for (size_t i = 0; i < n; ++i) {
      double val = 0.0;
      ReadScalarMember(agents[i], extra_members_[f], &val);
      extra_vals[f][i] = val;
    }
  }

  // ── Compute piece partition ───────────────────────────────────────────────
  auto* tinfo = ThreadInfo::GetInstance();
  uint64_t max_threads = tinfo->GetMaxThreads();
  uint64_t num_pieces =
      std::max<uint64_t>(1, std::min<uint64_t>(max_threads, n));
  uint64_t per_piece = (n + num_pieces - 1) / num_pieces;  // ceiling division

// ── Write one .vtu file per piece in parallel ─────────────────────────────
#pragma omp parallel for schedule(static, 1)
  for (uint64_t p = 0; p < num_pieces; ++p) {
    uint64_t begin = p * per_piece;
    if (begin >= n)
      continue;
    uint64_t count = std::min<uint64_t>(per_piece, n - begin);

    std::ostringstream vtu_name;
    vtu_name << output_dir_ << "/agents_" << step_ << "_p" << p << ".vtu";
    std::ofstream vtu(vtu_name.str(), std::ios::binary);

    // header_type="UInt32" means each appended array is preceded by a 4-byte
    // length field (not 8-byte), keeping the per-array overhead minimal.
    vtu << "<?xml version=\"1.0\"?>\n";
    vtu << "<VTKFile type=\"UnstructuredGrid\" version=\"0.1\""
           " byte_order=\"LittleEndian\" header_type=\"UInt32\">\n";
    vtu << "  <UnstructuredGrid>\n";
    vtu << "    <Piece NumberOfPoints=\"" << count << "\" NumberOfCells=\""
        << count << "\">\n";
    vtu << "      <PointData>\n";

    // The VTK "appended raw" format separates metadata (XML tags with offsets)
    // from binary payloads.  All byte offsets must be known before writing
    // any XML, so we collect (tag, size, data_ptr) entries first.
    // offset is the byte position of the 4-byte length prefix in the binary
    // block; the actual payload starts at offset+4.
    struct ArrayMeta {
      std::string tag;
      uint32_t nbytes;
      const char* data;
    };
    std::vector<ArrayMeta> metas;
    uint32_t offset = 0;

    auto append_array = [&](const std::string& type, const std::string& name,
                            int components, const void* buf, size_t elems,
                            size_t elem_size) {
      uint32_t bytes = static_cast<uint32_t>(elems * components * elem_size);
      std::ostringstream tag;
      tag << "        <DataArray type=\"" << type << "\" Name=\"" << name
          << "\" NumberOfComponents=\"" << components
          << "\" format=\"appended\" offset=\"" << offset << "\"/>\n";
      metas.push_back({tag.str(), bytes, reinterpret_cast<const char*>(buf)});
      offset += 4 + bytes;
    };

    // Slices into the pre-extracted flat arrays using `begin` as the offset.
    // No data is copied — the pointers reference the original buffers.
    append_array("UInt64", "Cell_ID", 1, &ids[begin], count, sizeof(uint64_t));
    append_array("Float64", "Diameter", 1, &diam[begin], count, sizeof(double));
    for (size_t f = 0; f < extra_members_.size(); ++f)
      append_array("Float64", extra_members_[f], 1, &extra_vals[f][begin],
                   count, sizeof(double));

    for (auto& m : metas)
      vtu << m.tag;
    vtu << "      </PointData>\n";

    vtu << "      <Points>\n";
    {
      std::ostringstream tag;
      tag << "        <DataArray type=\"Float64\" NumberOfComponents=\"3\""
             " format=\"appended\" offset=\""
          << offset << "\"/>\n";
      vtu << tag.str();
      metas.push_back({"", static_cast<uint32_t>(count * 3 * sizeof(double)),
                       reinterpret_cast<const char*>(&points[begin * 3])});
      offset += 4 + static_cast<uint32_t>(count * 3 * sizeof(double));
    }
    vtu << "      </Points>\n";

    // VTK_VERTEX (type code 1) is a 0-D cell with one node.
    // Connectivity: identity [0,1,…,count-1].
    // Offsets: cumulative [1,2,3,…,count].
    // Types: all 1 (VTK_VERTEX).
    std::vector<int32_t> conn(count), offs(count);
    std::vector<uint8_t> types_arr(count);
    for (uint64_t i = 0; i < count; ++i) {
      conn[i] = static_cast<int32_t>(i);
      offs[i] = static_cast<int32_t>(i + 1);
      types_arr[i] = 1;
    }

    vtu << "      <Cells>\n";
    {
      std::ostringstream tag;
      tag << "        <DataArray type=\"Int32\" Name=\"connectivity\""
             " format=\"appended\" offset=\""
          << offset << "\"/>\n";
      vtu << tag.str();
      metas.push_back({"", static_cast<uint32_t>(count * sizeof(int32_t)),
                       reinterpret_cast<const char*>(conn.data())});
      offset += 4 + static_cast<uint32_t>(count * sizeof(int32_t));
    }
    {
      std::ostringstream tag;
      tag << "        <DataArray type=\"Int32\" Name=\"offsets\""
             " format=\"appended\" offset=\""
          << offset << "\"/>\n";
      vtu << tag.str();
      metas.push_back({"", static_cast<uint32_t>(count * sizeof(int32_t)),
                       reinterpret_cast<const char*>(offs.data())});
      offset += 4 + static_cast<uint32_t>(count * sizeof(int32_t));
    }
    {
      std::ostringstream tag;
      tag << "        <DataArray type=\"UInt8\" Name=\"types\""
             " format=\"appended\" offset=\""
          << offset << "\"/>\n";
      vtu << tag.str();
      metas.push_back({"", static_cast<uint32_t>(count * sizeof(uint8_t)),
                       reinterpret_cast<const char*>(types_arr.data())});
      offset += 4 + static_cast<uint32_t>(count * sizeof(uint8_t));
    }
    vtu << "      </Cells>\n";

    vtu << "    </Piece>\n";
    vtu << "  </UnstructuredGrid>\n";

    // Each array in the AppendedData block: [4-byte UInt32 length][raw bytes].
    // Offsets in the XML header are byte positions relative to the character
    // immediately after the sentinel "_".
    vtu << "  <AppendedData encoding=\"raw\">\n_";
    for (auto& m : metas) {
      uint32_t sz = m.nbytes;
      vtu.write(reinterpret_cast<const char*>(&sz), sizeof(uint32_t));
      vtu.write(m.data, sz);
    }
    vtu << "\n  </AppendedData>\n</VTKFile>\n";
    vtu.close();
  }

  // step_ is NOT incremented here — WriteDiffusionStep() does it after both
  // file families are written so agents_{N} and diffusion_{name}_{N} always
  // share the same N.
  WritePvtu(static_cast<int>(num_pieces));
}

// -----------------------------------------------------------------------------
/// Read one scalar numeric data member from an agent object using ROOT's
/// runtime reflection API.
///
/// TClass::GetClass(typeid(*agent)) resolves the actual derived type (e.g.
/// "MyCell"), not the base class, so user-defined fields on custom agent
/// subclasses are found correctly.
///
/// TDataMember::GetOffset() returns the byte offset of the field — equivalent
/// to offsetof() but computed at runtime from the ROOT dictionary.
static bool ReadScalarMember(const Agent* agent, const std::string& name,
                             double* out) {
  TClass* cls = TClass::GetClass(typeid(*agent));
  if (!cls)
    return false;
  TDataMember* dm = cls->GetDataMember(name.c_str());
  if (!dm)
    return false;

  const char* addr = reinterpret_cast<const char*>(agent) + dm->GetOffset();
  std::string tname = dm->GetTypeName();

  if (tname == "double") {
    *out = *reinterpret_cast<const double*>(addr);
    return true;
  }
  if (tname == "float") {
    *out = static_cast<double>(*reinterpret_cast<const float*>(addr));
    return true;
  }
  if (tname == "int") {
    *out = static_cast<double>(*reinterpret_cast<const int*>(addr));
    return true;
  }
  if (tname == "uint64_t" || tname == "unsigned long" ||
      tname == "unsigned long long") {
    *out = static_cast<double>(*reinterpret_cast<const uint64_t*>(addr));
    return true;
  }
  return false;
}

// -----------------------------------------------------------------------------
/// Write the parallel agent index file (agents_{step}.pvtu).
///
/// Mirrors the PointData schema from the piece files so that ParaView can
/// discover available fields without loading every piece.
/// Uses extra_members_ (cached at construction) — no file I/O per call.
void StandaloneExporter::WritePvtu(int pieces) const {
  std::ostringstream name;
  name << output_dir_ << "/agents_" << step_ << ".pvtu";
  std::ofstream pvtu(name.str());

  pvtu << "<?xml version=\"1.0\"?>\n";
  pvtu << "<VTKFile type=\"PUnstructuredGrid\" version=\"0.1\""
          " byte_order=\"LittleEndian\">\n";
  pvtu << "  <PUnstructuredGrid>\n";

  pvtu << "    <PPointData>\n";
  pvtu << "      <PDataArray type=\"UInt64\"  Name=\"Cell_ID\""
          " NumberOfComponents=\"1\"/>\n";
  pvtu << "      <PDataArray type=\"Float64\" Name=\"Diameter\""
          " NumberOfComponents=\"1\"/>\n";
  for (const auto& field : extra_members_)
    pvtu << "      <PDataArray type=\"Float64\" Name=\"" << field
         << "\" NumberOfComponents=\"1\"/>\n";
  pvtu << "    </PPointData>\n";

  pvtu << "    <PPoints>\n";
  pvtu << "      <PDataArray type=\"Float64\" NumberOfComponents=\"3\"/>\n";
  pvtu << "    </PPoints>\n";

  for (int i = 0; i < pieces; ++i)
    pvtu << "    <Piece Source=\"agents_" << step_ << "_p" << i << ".vtu\"/>\n";

  pvtu << "  </PUnstructuredGrid>\n</VTKFile>\n";
  pvtu.close();
}

// -----------------------------------------------------------------------------
/// Dispatch diffusion export to the VTI (ImageData) implementation and
/// increment the step counter.
///
/// step_ is incremented here (not in WriteStep) so that agents_{N}_*.vtu and
/// diffusion_{name}_{N}_*.vti always share the same N for the same export.
void StandaloneExporter::WriteDiffusionStep() {
  WriteDiffusionStepVti();
  step_++;
}

// -----------------------------------------------------------------------------
/// Export diffusion grids as VTK ImageData (.vti / .pvti).
///
/// Each diffusion substance in [[visualize_diffusion]] is written as a
/// parallel ImageData dataset.  The grid is encoded with three scalars:
/// Origin at the first box centre, Spacing = box length, and WholeExtent
/// covering all N box centres per dimension.  No explicit geometry arrays
/// (Points or Cells) are written.
///
/// Data is stored as PointData — one value per VTK "node", which corresponds
/// to one BioDynaMo box centre.  This allows vtkSmartVolumeMapper to render
/// concentration fields directly without an intermediate CellDataToPointData
/// filter.
///
/// Z-slab parallelism: the grid is partitioned horizontally; each OpenMP
/// thread writes one .vti piece file independently.
///
/// Piece extent convention: non-last pieces include one shared-boundary node
/// (k_end = k_begin + k_len, the same index the next piece starts at) so
/// that adjacent extents overlap by one node and vtkXMLPImageDataReader
/// assembles the dataset without gaps.  The extra layer is zero-copy: the
/// pointer simply reads one more row from the grid's own storage.
void StandaloneExporter::WriteDiffusionStepVti() {
  auto* sim = Simulation::GetActive();
  auto* rm = sim->GetResourceManager();
  auto* param = sim->GetParam();

  for (const auto& vd : param->visualize_diffusion) {
    auto* grid = rm->GetDiffusionGrid(vd.name);
    if (!grid)
      continue;

    // ── Grid geometry ────────────────────────────────────────────────────
    const auto num_boxes = grid->GetNumBoxesArray();  // {nx, ny, nz}
    const auto dims = grid->GetDimensions();  // {xmin,xmax,ymin,ymax,zmin,zmax}
    const auto box = grid->GetBoxLength();

    const size_t nx = static_cast<size_t>(num_boxes[0]);
    const size_t ny = static_cast<size_t>(num_boxes[1]);
    const size_t nz = static_cast<size_t>(num_boxes[2]);

    // Origin = centre of the first diffusion box so that VTK "nodes" sit
    // exactly at BioDynaMo's box centres.
    const double ox = dims[0] + 0.5 * box;
    const double oy = dims[2] + 0.5 * box;
    const double oz = dims[4] + 0.5 * box;

    // Zero-copy pointers into the grid's own concentration/gradient arrays.
    // The DiffusionGrid object outlives all write calls in this loop.
    const real_t* conc = grid->GetAllConcentrations();
    const real_t* grad = grid->GetAllGradients();

    // ── Partition the Z dimension into slabs ─────────────────────────────
    auto* tinfo = ThreadInfo::GetInstance();
    uint64_t max_threads = tinfo->GetMaxThreads();
    uint64_t num_pieces = std::min<uint64_t>(
        std::max<uint64_t>(1, nz), std::max<uint64_t>(1, max_threads));
    uint64_t boxes_per_piece = (nz + num_pieces - 1) / num_pieces;  // ceil

    const char* rt = (sizeof(real_t) == 4) ? "Float32" : "Float64";

#pragma omp parallel for schedule(static, 1)
    for (uint64_t p = 0; p < num_pieces; ++p) {
      uint64_t k_begin = p * boxes_per_piece;
      if (k_begin >= nz)
        continue;
      uint64_t k_len = std::min<uint64_t>(boxes_per_piece, nz - k_begin);

      // k_end is the inclusive last Z-point index written by this piece.
      // Non-last pieces share one boundary node with the adjacent piece;
      // the last piece ends at nz-1 and writes no extra node.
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

      std::ostringstream vti_name;
      vti_name << output_dir_ << "/diffusion_" << vd.name << "_" << step_
               << "_p" << p << ".vti";
      std::ofstream vti(vti_name.str(), std::ios::binary);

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

      // Grid layout is Z-outer, Y-middle, X-inner, so the slab starting at
      // k_begin is contiguous in memory: conc[k_begin*nx*ny ... ].
      // For non-last pieces, layers = k_len+1, reading one extra row from
      // the next slab (zero-copy, the array is always fully allocated).
      const uint64_t data_start = k_begin * static_cast<uint64_t>(nx * ny);
      if (vd.concentration)
        append_array(rt, "Substance Concentration", 1, &conc[data_start],
                     piece_cells, sizeof(real_t));
      if (vd.gradient)
        // Gradients are interleaved (gx,gy,gz per box).
        append_array(rt, "Diffusion Gradient", 3, &grad[data_start * 3],
                     piece_cells, sizeof(real_t));

      for (auto& m : metas)
        vti << m.tag;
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
      vti.close();
    }

    WriteDiffusionPvti(vd.name, vd.concentration, vd.gradient, nx, ny, nz, ox,
                       oy, oz, box, static_cast<int>(num_pieces),
                       static_cast<size_t>(boxes_per_piece));
  }
}

// -----------------------------------------------------------------------------
/// Write the parallel VTI index file (diffusion_{name}_{step}.pvti).
///
/// PImageData format carries WholeExtent, Origin, and Spacing at the top
/// level so that ParaView can reconstruct the full grid without loading
/// individual piece files first.
///
/// Each <Piece> entry lists its Z-slab Extent and the path to the
/// corresponding .vti file.  Non-last pieces share a boundary node with
/// the adjacent piece (same convention as the piece files).
void StandaloneExporter::WriteDiffusionPvti(
    const std::string& name, bool has_concentration, bool has_gradient,
    std::size_t nx, std::size_t ny, std::size_t nz, double ox, double oy,
    double oz, double spacing, int pieces, std::size_t boxes_per_piece) const {
  const char* rt = (sizeof(real_t) == 4) ? "Float32" : "Float64";

  std::ostringstream pvti_name;
  pvti_name << output_dir_ << "/diffusion_" << name << "_" << step_ << ".pvti";
  std::ofstream pvti(pvti_name.str());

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
  if (has_concentration)
    pvti << "      <PDataArray type=\"" << rt
         << "\" Name=\"Substance Concentration\" NumberOfComponents=\"1\"/>\n";
  if (has_gradient)
    pvti << "      <PDataArray type=\"" << rt
         << "\" Name=\"Diffusion Gradient\" NumberOfComponents=\"3\"/>\n";
  pvti << "    </PPointData>\n";

  for (int i = 0; i < pieces; ++i) {
    size_t k0 = static_cast<size_t>(i) * boxes_per_piece;
    size_t k1 =
        std::min(k0 + boxes_per_piece, nz - 1);  // inclusive, shared or last
    pvti << "    <Piece"
         << " Extent=\"0 " << nx - 1 << " 0 " << ny - 1 << " " << k0 << " "
         << k1 << "\""
         << " Source=\"diffusion_" << name << "_" << step_ << "_p" << i
         << ".vti\"/>\n";
  }

  pvti << "  </PImageData>\n</VTKFile>\n";
  pvti.close();
}

}  // namespace bdm
