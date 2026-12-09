#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "worker/loaders/occt_loader.h"

#if defined(PULSE_CAD_HAS_OCCT) && PULSE_CAD_HAS_OCCT

#include <BRepAdaptor_Curve.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepBndLib.hxx>
#include <BRepLib_ToolTriangulatedShape.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GCPnts_QuasiUniformDeflection.hxx>
#include <IGESCAFControl_Reader.hxx>
#include <IGESControl_Controller.hxx>
#include <IGESControl_Reader.hxx>
#include <IGESControl_Writer.hxx>
#include <Interface_Static.hxx>
#include <Poly_Polygon3D.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>
#include <Quantity_ColorRGBA.hxx>
#include <Resource_FormatType.hxx>
#include <STEPCAFControl_Reader.hxx>
#include <STEPCAFControl_Writer.hxx>
#include <STEPControl_Reader.hxx>
#include <STEPControl_Writer.hxx>
#include <Standard_Failure.hxx>
#include <StepData_StepModel.hxx>
#include <TCollection_ExtendedString.hxx>
#include <TDF_Label.hxx>
#include <TDF_LabelSequence.hxx>
#include <TDataStd_Name.hxx>
#include <TDocStd_Document.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <XCAFApp_Application.hxx>
#include <XCAFDoc_ColorTool.hxx>
#include <XCAFDoc_DocumentTool.hxx>
#include <XCAFDoc_ShapeTool.hxx>
#include <gp_Ax2.hxx>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace pulse_cad {
namespace {

constexpr Color4 kDefaultCadColor{0.68f, 0.75f, 0.82f, 1.0f};
constexpr Color4 kDefaultEdgeColor{0.15f, 0.19f, 0.25f, 0.80f};

class XcafDocument {
public:
    XcafDocument() { app_->NewDocument("MDTV-XCAF", document); }
    ~XcafDocument() { if (!document.IsNull()) app_->Close(document); }
    XcafDocument(const XcafDocument&) = delete;
    XcafDocument& operator=(const XcafDocument&) = delete;

    Handle(TDocStd_Document) document;

private:
    Handle(XCAFApp_Application) app_ = XCAFApp_Application::GetApplication();
};

std::string PathToUtf8String(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

bool IsStrictUtf8(const uint8_t* data, size_t size, bool& has_non_ascii) noexcept {
    has_non_ascii = false;
    size_t i = 0;
    while (i < size) {
        const uint8_t c = data[i];
        if (c < 0x80u) {
            ++i;
            continue;
        }
        has_non_ascii = true;
        if ((c & 0xE0u) == 0xC0u) {
            if (i + 1u >= size || c < 0xC2u || (data[i + 1u] & 0xC0u) != 0x80u) return false;
            i += 2u;
        } else if ((c & 0xF0u) == 0xE0u) {
            if (i + 2u >= size) return false;
            const uint8_t c1 = data[i + 1u], c2 = data[i + 2u];
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u) return false;
            if (c == 0xE0u && c1 < 0xA0u) return false; // overlong
            if (c == 0xEDu && c1 >= 0xA0u) return false; // surrogate
            i += 3u;
        } else if ((c & 0xF8u) == 0xF0u) {
            if (i + 3u >= size) return false;
            const uint8_t c1 = data[i + 1u], c2 = data[i + 2u], c3 = data[i + 3u];
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u) return false;
            if (c == 0xF0u && c1 < 0x90u) return false;
            if (c > 0xF4u || (c == 0xF4u && c1 > 0x8Fu)) return false;
            i += 4u;
        } else {
            return false;
        }
    }
    return true;
}

#ifdef _WIN32
std::string DecodeCodePageToUtf8(const std::string& raw, UINT codepage) {
    const DWORD flags = MB_ERR_INVALID_CHARS;
    const int wlen = MultiByteToWideChar(codepage, flags, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (wlen <= 0) return {};
    std::wstring wide(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(codepage, flags, raw.data(), static_cast<int>(raw.size()), wide.data(), wlen);
    const int ulen = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wlen, nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return {};
    std::string utf8(static_cast<size_t>(ulen), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), wlen, utf8.data(), ulen, nullptr, nullptr);
    return utf8;
}
#endif

std::string ExtendedToUtf8(const TCollection_ExtendedString& ext, bool legacy_iges_label) {
    const Standard_Integer nchars = ext.Length();
    if (nchars <= 0) return {};

#ifdef _WIN32
    // Legacy IGES labels can contain raw bytes widened by OCCT. STEP has already been decoded.
    if (legacy_iges_label) {
        bool all_latin1 = true;
        bool has_high_byte = false;
        std::string raw_bytes;
        raw_bytes.reserve(static_cast<size_t>(nchars));
        for (Standard_Integer i = 1; i <= nchars; ++i) {
            const Standard_ExtCharacter ch = ext.Value(i);
            if (ch > 0x00FFu) {
                all_latin1 = false;
                break;
            }
            if (ch >= 0x0080u) has_high_byte = true;
            raw_bytes.push_back(static_cast<char>(ch & 0xFFu));
        }
        if (all_latin1 && has_high_byte) {
            bool dummy = false;
            if (IsStrictUtf8(reinterpret_cast<const uint8_t*>(raw_bytes.data()), raw_bytes.size(), dummy)) {
                return raw_bytes;
            }
            if (std::string utf8 = DecodeCodePageToUtf8(raw_bytes, 936u); !utf8.empty()) {
                return utf8;
            }
        }
    }
#endif

    const Standard_Integer len = ext.LengthOfCString();
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len) + 1u, '\0');
    Standard_PCharacter ptr = out.data();
    const Standard_Integer written = ext.ToUTF8CString(ptr);
    out.resize(static_cast<size_t>((std::max)(0, written)));
    return out;
}

std::string ReadLabelName(const TDF_Label& label, bool legacy_iges_label) {
    if (label.IsNull()) return {};
    Handle(TDataStd_Name) attr;
    if (label.FindAttribute(TDataStd_Name::GetID(), attr) && !attr.IsNull()) {
        std::string s = ExtendedToUtf8(attr->Get(), legacy_iges_label);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\n' || s.back() == '\t')) {
            s.pop_back();
        }
        return s;
    }
    return {};
}

Color4 ResolveShapeColor(
    const Handle(XCAFDoc_ColorTool)& color_tool,
    const TopoDS_Shape& shape,
    const Color4& fallback) noexcept {
    if (color_tool.IsNull()) {
        return fallback;
    }
    Quantity_ColorRGBA rgba;
    if (color_tool->GetColor(shape, XCAFDoc_ColorSurf, rgba) ||
        color_tool->GetColor(shape, XCAFDoc_ColorGen, rgba) ||
        color_tool->GetColor(shape, XCAFDoc_ColorCurv, rgba)) {
        const Quantity_Color rgb = rgba.GetRGB();
        return {
            static_cast<float>(rgb.Red()),
            static_cast<float>(rgb.Green()),
            static_cast<float>(rgb.Blue()),
            static_cast<float>(rgba.Alpha()),
        };
    }
    return fallback;
}

Color4 ResolveLabelColor(
    const Handle(XCAFDoc_ColorTool)& color_tool,
    const TDF_Label& label,
    const Color4& fallback) noexcept {
    if (color_tool.IsNull() || label.IsNull()) {
        return fallback;
    }
    Quantity_ColorRGBA rgba;
    if (color_tool->GetColor(label, XCAFDoc_ColorSurf, rgba) ||
        color_tool->GetColor(label, XCAFDoc_ColorGen, rgba) ||
        color_tool->GetColor(label, XCAFDoc_ColorCurv, rgba)) {
        const Quantity_Color rgb = rgba.GetRGB();
        return {
            static_cast<float>(rgb.Red()),
            static_cast<float>(rgb.Green()),
            static_cast<float>(rgb.Blue()),
            static_cast<float>(rgba.Alpha()),
        };
    }
    return fallback;
}

Vec3 ComputeTriNormal(const gp_Pnt& a, const gp_Pnt& b, const gp_Pnt& c) noexcept {
    const gp_Vec u(a, b);
    const gp_Vec v(a, c);
    gp_Vec n = u.Crossed(v);
    const double len = n.Magnitude();
    if (len > 1e-12) {
        n.Divide(len);
        return {static_cast<float>(n.X()), static_cast<float>(n.Y()), static_cast<float>(n.Z())};
    }
    return {0.0f, 0.0f, 1.0f};
}

struct PartInput {
    TopoDS_Shape shape;
    Color4 default_color = kDefaultCadColor;
    std::string name;
    int32_t parent_tree_node = 0;
};

int32_t AddTreeNode(CadMesh& mesh, int32_t parent_idx, int32_t part_idx, std::string name) {
    CadTreeNode node{};
    node.parent_index = parent_idx;
    node.part_index = part_idx;
    node.name = std::move(name);
    const int32_t idx = static_cast<int32_t>(mesh.tree_nodes.size());
    mesh.tree_nodes.push_back(std::move(node));
    return idx;
}

void CollectXcafHierarchy(
    const Handle(XCAFDoc_ShapeTool)& shape_tool,
    const Handle(XCAFDoc_ColorTool)& color_tool,
    const TDF_Label& label,
    const TopLoc_Location& parent_loc,
    const Color4& inherited_color,
    int32_t parent_tree_idx,
    const std::string& ref_name_override,
    bool legacy_iges_label,
    CadMesh& out_mesh,
    std::vector<PartInput>& out_parts) {
    if (label.IsNull()) return;

    const Color4 cur_color = ResolveLabelColor(color_tool, label, inherited_color);
    std::string label_name = ReadLabelName(label, legacy_iges_label);
    if (label_name.empty()) {
        label_name = ref_name_override;
    }

    if (shape_tool->IsReference(label)) {
        TDF_Label ref_label;
        if (shape_tool->GetReferredShape(label, ref_label)) {
            const TopLoc_Location next_loc = parent_loc * shape_tool->GetLocation(label);
            std::string chosen_name = !label_name.empty() ? label_name : ReadLabelName(ref_label, legacy_iges_label);
            CollectXcafHierarchy(shape_tool, color_tool, ref_label, next_loc, cur_color,
                parent_tree_idx, chosen_name, legacy_iges_label, out_mesh, out_parts);
        }
        return;
    }

    if (shape_tool->IsAssembly(label)) {
        const std::string asm_name = !label_name.empty() ? label_name : ("装配体 " + std::to_string(out_mesh.tree_nodes.size()));
        const int32_t asm_node = AddTreeNode(out_mesh, parent_tree_idx, -1, asm_name);
        TDF_LabelSequence comps;
        shape_tool->GetComponents(label, comps);
        for (Standard_Integer i = 1; i <= comps.Length(); ++i) {
            CollectXcafHierarchy(shape_tool, color_tool, comps.Value(i), parent_loc, cur_color,
                asm_node, {}, legacy_iges_label, out_mesh, out_parts);
        }
        return;
    }

    TopoDS_Shape shape = shape_tool->GetShape(label);
    if (!shape.IsNull()) {
        if (!parent_loc.IsIdentity()) {
            shape = shape.Moved(parent_loc);
        }
        const std::string part_name = !label_name.empty() ? label_name : ("零件 " + std::to_string(out_parts.size() + 1u));
        out_parts.push_back({shape, cur_color, part_name, parent_tree_idx});
    }
}

void ExpandSinglePartIfNeeded(const PartInput& input, CadMesh& out_mesh, std::vector<PartInput>& expanded) {
    if (input.shape.IsNull()) return;

    TopTools_IndexedMapOfShape solids;
    TopExp::MapShapes(input.shape, TopAbs_SOLID, solids);
    if (solids.Extent() > 1) {
        const int32_t grp = AddTreeNode(out_mesh, input.parent_tree_node, -1, input.name);
        for (Standard_Integer i = 1; i <= solids.Extent(); ++i) {
            expanded.push_back({solids(i), input.default_color, "实体 " + std::to_string(i), grp});
        }
        return;
    }

    TopTools_IndexedMapOfShape shells;
    TopExp::MapShapes(input.shape, TopAbs_SHELL, shells);
    if (shells.Extent() > 1) {
        const int32_t grp = AddTreeNode(out_mesh, input.parent_tree_node, -1, input.name);
        for (Standard_Integer i = 1; i <= shells.Extent(); ++i) {
            expanded.push_back({shells(i), input.default_color, "壳体 " + std::to_string(i), grp});
        }
        return;
    }

    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(input.shape, TopAbs_FACE, faces);
    if (faces.Extent() > 1 && faces.Extent() <= 256) {
        const int32_t grp = AddTreeNode(out_mesh, input.parent_tree_node, -1, input.name);
        for (Standard_Integer i = 1; i <= faces.Extent(); ++i) {
            expanded.push_back({faces(i), input.default_color, "曲面 " + std::to_string(i), grp});
        }
        return;
    }

    expanded.push_back(input);
}

void AppendPartGeometry(
    const PartInput& input,
    const Handle(XCAFDoc_ColorTool)& color_tool,
    double linear_deflection,
    CadMesh& out_mesh) {
    CadPart part{};
    part.name = input.name;
    part.index_start = static_cast<uint32_t>(out_mesh.indices.size());
    part.edge_start = static_cast<uint32_t>(out_mesh.edge_vertices.size());

    const Color4 root_color = ResolveShapeColor(color_tool, input.shape, input.default_color);

    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(input.shape, TopAbs_FACE, faces);
    const uint32_t local_faces = static_cast<uint32_t>(faces.Extent());
    out_mesh.face_count += local_faces;

    for (Standard_Integer fi = 1; fi <= faces.Extent(); ++fi) {
        const TopoDS_Face& face = TopoDS::Face(faces(fi));
        TopLoc_Location loc;
        Handle(Poly_Triangulation) tri = BRep_Tool::Triangulation(face, loc);
        if (tri.IsNull() || tri->NbTriangles() <= 0 || tri->NbNodes() <= 0) {
            continue;
        }

        BRepLib_ToolTriangulatedShape::ComputeNormals(face, tri);
        const bool has_normals = tri->HasNormals();
        const gp_Trsf trsf = loc.Transformation();
        const bool reversed = (face.Orientation() == TopAbs_REVERSED);
        const Color4 face_color = ResolveShapeColor(color_tool, face, root_color);

        const uint32_t base_index = static_cast<uint32_t>(out_mesh.vertices.size());
        const int nb_nodes = tri->NbNodes();
        out_mesh.vertices.reserve(out_mesh.vertices.size() + static_cast<size_t>(nb_nodes));

        for (int ni = 1; ni <= nb_nodes; ++ni) {
            gp_Pnt p = tri->Node(ni);
            if (!loc.IsIdentity()) {
                p.Transform(trsf);
            }
            float nx = 0.0f, ny = 0.0f, nz = 1.0f;
            if (has_normals) {
                gp_Dir d = tri->Normal(ni);
                if (!loc.IsIdentity()) {
                    d.Transform(trsf);
                }
                if (reversed) {
                    d.Reverse();
                }
                nx = static_cast<float>(d.X());
                ny = static_cast<float>(d.Y());
                nz = static_cast<float>(d.Z());
            }
            const float px = static_cast<float>(p.X());
            const float py = static_cast<float>(p.Y());
            const float pz = static_cast<float>(p.Z());
            out_mesh.vertices.push_back({px, py, pz, nx, ny, nz, face_color.r, face_color.g, face_color.b, face_color.a});
            part.bounds.Expand(px, py, pz);
            out_mesh.bounds.Expand(px, py, pz);
        }

        const int nb_tris = tri->NbTriangles();
        out_mesh.indices.reserve(out_mesh.indices.size() + static_cast<size_t>(nb_tris) * 3u);
        for (int ti = 1; ti <= nb_tris; ++ti) {
            Standard_Integer n1 = 0, n2 = 0, n3 = 0;
            tri->Triangle(ti).Get(n1, n2, n3);
            if (reversed) {
                std::swap(n2, n3);
            }
            const uint32_t i1 = base_index + static_cast<uint32_t>(n1 - 1);
            const uint32_t i2 = base_index + static_cast<uint32_t>(n2 - 1);
            const uint32_t i3 = base_index + static_cast<uint32_t>(n3 - 1);
            out_mesh.indices.push_back(i1);
            out_mesh.indices.push_back(i2);
            out_mesh.indices.push_back(i3);

            if (!has_normals) {
                const auto& v1 = out_mesh.vertices[i1];
                const auto& v2 = out_mesh.vertices[i2];
                const auto& v3 = out_mesh.vertices[i3];
                const Vec3 fn = ComputeTriNormal(
                    gp_Pnt(v1.px, v1.py, v1.pz),
                    gp_Pnt(v2.px, v2.py, v2.pz),
                    gp_Pnt(v3.px, v3.py, v3.pz));
                out_mesh.vertices[i1].nx = fn.x; out_mesh.vertices[i1].ny = fn.y; out_mesh.vertices[i1].nz = fn.z;
                out_mesh.vertices[i2].nx = fn.x; out_mesh.vertices[i2].ny = fn.y; out_mesh.vertices[i2].nz = fn.z;
                out_mesh.vertices[i3].nx = fn.x; out_mesh.vertices[i3].ny = fn.y; out_mesh.vertices[i3].nz = fn.z;
            }
        }
    }

    // Extract topological CAD edges, skipping periodic closed seam edges on smooth cylinders/cones.
    TopTools_IndexedDataMapOfShapeListOfShape edge_to_faces;
    TopExp::MapShapesAndAncestors(input.shape, TopAbs_EDGE, TopAbs_FACE, edge_to_faces);

    for (Standard_Integer ei = 1; ei <= edge_to_faces.Extent(); ++ei) {
        const TopoDS_Edge& edge = TopoDS::Edge(edge_to_faces.FindKey(ei));
        if (BRep_Tool::Degenerated(edge)) {
            continue;
        }
        const TopTools_ListOfShape& adj_faces = edge_to_faces.FindFromIndex(ei);
        if (adj_faces.Extent() >= 1 && adj_faces.Extent() <= 2 &&
            BRep_Tool::IsClosed(edge, TopoDS::Face(adj_faces.First()))) {
            continue;
        }

        // Prefer analytical curve sampling for smooth circular arcs/fillets; fallback to mesh polygons.
        bool emitted_curve = false;
        try {
            BRepAdaptor_Curve curve(edge);
            GCPnts_QuasiUniformDeflection sampler(curve, (std::max)(linear_deflection * 0.75, 1e-4));
            if (sampler.IsDone() && sampler.NbPoints() >= 2 && sampler.NbPoints() <= 2048) {
                for (Standard_Integer i = 1; i < sampler.NbPoints(); ++i) {
                    const gp_Pnt a = sampler.Value(i);
                    const gp_Pnt b = sampler.Value(i + 1);
                    out_mesh.edge_vertices.push_back({static_cast<float>(a.X()), static_cast<float>(a.Y()), static_cast<float>(a.Z()),
                        kDefaultEdgeColor.r, kDefaultEdgeColor.g, kDefaultEdgeColor.b, kDefaultEdgeColor.a});
                    out_mesh.edge_vertices.push_back({static_cast<float>(b.X()), static_cast<float>(b.Y()), static_cast<float>(b.Z()),
                        kDefaultEdgeColor.r, kDefaultEdgeColor.g, kDefaultEdgeColor.b, kDefaultEdgeColor.a});
                }
                emitted_curve = true;
            }
        } catch (...) {
        }
        if (emitted_curve) continue;

        TopLoc_Location edge_loc;
        Handle(Poly_Polygon3D) poly3d = BRep_Tool::Polygon3D(edge, edge_loc);
        if (!poly3d.IsNull() && poly3d->NbNodes() >= 2) {
            const gp_Trsf trsf = edge_loc.Transformation();
            const TColgp_Array1OfPnt& nodes = poly3d->Nodes();
            for (Standard_Integer i = nodes.Lower(); i < nodes.Upper(); ++i) {
                gp_Pnt a = nodes(i);
                gp_Pnt b = nodes(i + 1);
                if (!edge_loc.IsIdentity()) {
                    a.Transform(trsf);
                    b.Transform(trsf);
                }
                out_mesh.edge_vertices.push_back({static_cast<float>(a.X()), static_cast<float>(a.Y()), static_cast<float>(a.Z()),
                    kDefaultEdgeColor.r, kDefaultEdgeColor.g, kDefaultEdgeColor.b, kDefaultEdgeColor.a});
                out_mesh.edge_vertices.push_back({static_cast<float>(b.X()), static_cast<float>(b.Y()), static_cast<float>(b.Z()),
                    kDefaultEdgeColor.r, kDefaultEdgeColor.g, kDefaultEdgeColor.b, kDefaultEdgeColor.a});
            }
            continue;
        }

        Handle(Poly_Triangulation) edge_tri;
        Handle(Poly_PolygonOnTriangulation) poly_on_tri;
        BRep_Tool::PolygonOnTriangulation(edge, poly_on_tri, edge_tri, edge_loc);
        if (!poly_on_tri.IsNull() && !edge_tri.IsNull() && poly_on_tri->NbNodes() >= 2) {
            const gp_Trsf trsf = edge_loc.Transformation();
            const TColStd_Array1OfInteger& node_indices = poly_on_tri->Nodes();
            for (Standard_Integer i = node_indices.Lower(); i < node_indices.Upper(); ++i) {
                gp_Pnt a = edge_tri->Node(node_indices(i));
                gp_Pnt b = edge_tri->Node(node_indices(i + 1));
                if (!edge_loc.IsIdentity()) {
                    a.Transform(trsf);
                    b.Transform(trsf);
                }
                out_mesh.edge_vertices.push_back({static_cast<float>(a.X()), static_cast<float>(a.Y()), static_cast<float>(a.Z()),
                    kDefaultEdgeColor.r, kDefaultEdgeColor.g, kDefaultEdgeColor.b, kDefaultEdgeColor.a});
                out_mesh.edge_vertices.push_back({static_cast<float>(b.X()), static_cast<float>(b.Y()), static_cast<float>(b.Z()),
                    kDefaultEdgeColor.r, kDefaultEdgeColor.g, kDefaultEdgeColor.b, kDefaultEdgeColor.a});
            }
        }
    }

    part.index_count = static_cast<uint32_t>(out_mesh.indices.size()) - part.index_start;
    part.edge_count = static_cast<uint32_t>(out_mesh.edge_vertices.size()) - part.edge_start;
    if (part.index_count > 0) {
        const int32_t part_idx = static_cast<int32_t>(out_mesh.parts.size());
        const int32_t node_idx = AddTreeNode(out_mesh, input.parent_tree_node, part_idx, part.name);
        out_mesh.tree_nodes[node_idx].face_count = local_faces;
        out_mesh.tree_nodes[node_idx].triangle_count = part.index_count / 3u;
        part.tree_node_index = node_idx;
        out_mesh.parts.push_back(std::move(part));
    }
}

void TessellateParts(
    const std::vector<PartInput>& raw_parts,
    const Handle(XCAFDoc_ColorTool)& color_tool,
    const std::string& root_name,
    CadMesh& out_mesh) {
    if (raw_parts.empty()) return;

    std::vector<PartInput> parts;
    if (raw_parts.size() == 1u) {
        ExpandSinglePartIfNeeded(raw_parts[0], out_mesh, parts);
    } else {
        parts = raw_parts;
    }

    TopoDS_Compound whole;
    BRep_Builder builder;
    builder.MakeCompound(whole);
    for (const auto& p : parts) {
        if (!p.shape.IsNull()) {
            builder.Add(whole, p.shape);
        }
    }

    Bnd_Box bbox;
    BRepBndLib::Add(whole, bbox);
    double diag = 100.0;
    if (!bbox.IsVoid()) {
        double xmin = 0, ymin = 0, zmin = 0, xmax = 0, ymax = 0, zmax = 0;
        bbox.Get(xmin, ymin, zmin, xmax, ymax, zmax);
        const double dx = xmax - xmin, dy = ymax - ymin, dz = zmax - zmin;
        diag = (std::max)(std::sqrt(dx * dx + dy * dy + dz * dz), 1e-3);
    }

    // Finer tessellation & angular tolerance for smooth circular bores, fillets and edges.
    const double linear_deflection = (std::clamp)(diag * 0.0018, 1e-4, 3.0);
    const double angular_deflection = 0.24;
    BRepMesh_IncrementalMesh mesher(whole, linear_deflection, Standard_False, angular_deflection, Standard_True);

    for (const auto& p : parts) {
        if (!p.shape.IsNull()) {
            AppendPartGeometry(p, color_tool, linear_deflection, out_mesh);
        }
    }

    out_mesh.solid_count = static_cast<uint32_t>(out_mesh.parts.size());
    out_mesh.FinalizeExplodeVectors();
    out_mesh.EnsureTreePopulated(root_name);
}

void ExtractXcafDocument(const Handle(TDocStd_Document)& doc, const std::string& file_stem,
                         bool legacy_iges_labels, CadMesh& out_mesh) {
    Handle(XCAFDoc_ShapeTool) shape_tool = XCAFDoc_DocumentTool::ShapeTool(doc->Main());
    Handle(XCAFDoc_ColorTool) color_tool = XCAFDoc_DocumentTool::ColorTool(doc->Main());
    TDF_LabelSequence free_shapes;
    shape_tool->GetFreeShapes(free_shapes);

    const int32_t root_idx = AddTreeNode(out_mesh, -1, -1, file_stem.empty() ? "CAD 装配体" : file_stem);
    std::vector<PartInput> parts;
    for (Standard_Integer i = 1; i <= free_shapes.Length(); ++i) {
        CollectXcafHierarchy(shape_tool, color_tool, free_shapes.Value(i), TopLoc_Location(),
            kDefaultCadColor, root_idx, {}, legacy_iges_labels, out_mesh, parts);
    }
    TessellateParts(parts, color_tool, file_stem, out_mesh);
}

} // namespace

bool HasOcctSupport() noexcept { return true; }

WorkerStatus LoadOcctFile(const std::filesystem::path& path, OcctFormat format, CadMesh& out_mesh, std::string& error) {
    out_mesh = {};
    const std::string file_stem = PathToUtf8String(path.filename());
    try {
        if (format == OcctFormat::Brep) {
            std::ifstream stream(path, std::ios::binary);
            if (!stream) {
                error = "Failed to open BREP file.";
                return WorkerStatus::LoadFailed;
            }
            TopoDS_Shape shape;
            BRep_Builder builder;
            BRepTools::Read(shape, stream, builder);
            if (shape.IsNull()) {
                error = "Failed to parse BREP geometry.";
                return WorkerStatus::LoadFailed;
            }
            out_mesh.format = "BREP";
            const int32_t root_idx = AddTreeNode(out_mesh, -1, -1, file_stem);
            std::vector<PartInput> single{{shape, kDefaultCadColor, "BREP 模型", root_idx}};
            TessellateParts(single, Handle(XCAFDoc_ColorTool)(), file_stem, out_mesh);
            return out_mesh.Empty() ? WorkerStatus::EmptyGeometry : WorkerStatus::Ok;
        }

        if (format == OcctFormat::Step) {
            out_mesh.format = "STEP";
            Interface_Static::SetCVal("read.step.codepage", "UTF8");

            std::ifstream file_in(path, std::ios::binary);
            if (!file_in) {
                error = "Failed to open STEP file.";
                return WorkerStatus::LoadFailed;
            }
            std::string raw_bytes((std::istreambuf_iterator<char>(file_in)), std::istreambuf_iterator<char>());
            if (raw_bytes.empty()) {
                error = "STEP file is empty.";
                return WorkerStatus::LoadFailed;
            }

#ifdef _WIN32
            // Many Chinese CAD tools (SolidWorks/UG/Creo/CATIA on Chinese Windows) write raw GBK/GB18030
            // bytes inside STEP string literals. Transcoding non-UTF-8 STEP text from CP936 (GBK) to UTF-8
            // before OCCT lexes the stream prevents both OCCT's incomplete GBK table bugs and 0x5C trail-byte escapes.
            bool has_non_ascii = false;
            const bool valid_utf8 = IsStrictUtf8(
                reinterpret_cast<const uint8_t*>(raw_bytes.data()), raw_bytes.size(), has_non_ascii);
            if (has_non_ascii && !valid_utf8) {
                std::string transcoded = DecodeCodePageToUtf8(raw_bytes, 936u);
                if (!transcoded.empty()) {
                    raw_bytes = std::move(transcoded);
                }
            }
#endif

            XcafDocument xcaf;

            STEPCAFControl_Reader caf_reader;
            caf_reader.SetColorMode(Standard_True);
            caf_reader.SetNameMode(Standard_True);
            caf_reader.SetLayerMode(Standard_False);

            std::istringstream stream(raw_bytes, std::ios::binary);
            if (caf_reader.ReadStream(file_stem.c_str(), stream) == IFSelect_RetDone) {
                if (Handle(StepData_StepModel) sm = caf_reader.ChangeReader().StepModel(); !sm.IsNull()) {
                    sm->SetSourceCodePage(Resource_FormatType_UTF8);
                }
                if (caf_reader.Transfer(xcaf.document)) {
                    ExtractXcafDocument(xcaf.document, file_stem, false, out_mesh);
                    if (!out_mesh.Empty()) {
                        return WorkerStatus::Ok;
                    }
                }
            }

            out_mesh = {};
            out_mesh.format = "STEP";
            std::istringstream fallback_stream(raw_bytes, std::ios::binary);
            STEPControl_Reader reader;
            if (reader.ReadStream(file_stem.c_str(), fallback_stream) != IFSelect_RetDone) {
                error = "Failed to parse STEP file.";
                return WorkerStatus::LoadFailed;
            }
            reader.TransferRoots();
            const int32_t root_idx = AddTreeNode(out_mesh, -1, -1, file_stem);
            std::vector<PartInput> single{{reader.OneShape(), kDefaultCadColor, "STEP 模型", root_idx}};
            TessellateParts(single, Handle(XCAFDoc_ColorTool)(), file_stem, out_mesh);
            return out_mesh.Empty() ? WorkerStatus::EmptyGeometry : WorkerStatus::Ok;
        }

        if (format == OcctFormat::Iges) {
            out_mesh.format = "IGES";
            const std::string utf8_path = PathToUtf8String(path);
            XcafDocument xcaf;

            IGESCAFControl_Reader caf_reader;
            caf_reader.SetColorMode(Standard_True);
            caf_reader.SetNameMode(Standard_True);
            caf_reader.SetLayerMode(Standard_False);
            if (caf_reader.ReadFile(utf8_path.c_str()) == IFSelect_RetDone && caf_reader.Transfer(xcaf.document)) {
                ExtractXcafDocument(xcaf.document, file_stem, true, out_mesh);
                if (!out_mesh.Empty()) {
                    return WorkerStatus::Ok;
                }
            }

            out_mesh = {};
            out_mesh.format = "IGES";
            IGESControl_Reader reader;
            if (reader.ReadFile(utf8_path.c_str()) != IFSelect_RetDone) {
                error = "Failed to parse IGES file.";
                return WorkerStatus::LoadFailed;
            }
            reader.TransferRoots();
            const int32_t root_idx = AddTreeNode(out_mesh, -1, -1, file_stem);
            std::vector<PartInput> single{{reader.OneShape(), kDefaultCadColor, "IGES 模型", root_idx}};
            TessellateParts(single, Handle(XCAFDoc_ColorTool)(), file_stem, out_mesh);
            return out_mesh.Empty() ? WorkerStatus::EmptyGeometry : WorkerStatus::Ok;
        }

        error = "Unsupported OCCT format.";
        return WorkerStatus::UnsupportedFormat;
    } catch (const Standard_Failure& ex) {
        error = ex.GetMessageString() ? ex.GetMessageString() : "OCCT exception while loading CAD file.";
        return WorkerStatus::LoadFailed;
    } catch (const std::exception& ex) {
        error = ex.what();
        return WorkerStatus::LoadFailed;
    } catch (...) {
        error = "Unknown exception inside OCCT loader.";
        return WorkerStatus::LoadFailed;
    }
}

bool GenerateOcctTestFixtures(const std::filesystem::path& output_dir, std::string& error) {
    try {
        const TopoDS_Shape bore = BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0.0, 0.0, -2.0), gp_Dir(0.0, 0.0, 1.0)), 7.0, 42.0).Shape();
        const TopoDS_Shape base_plate = BRepAlgoAPI_Cut(
            BRepPrimAPI_MakeBox(gp_Pnt(-32.0, -22.0, 0.0), 64.0, 44.0, 10.0).Shape(), bore).Shape();
        const TopoDS_Shape center_sleeve = BRepAlgoAPI_Cut(
            BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(0.0, 0.0, 10.0), gp_Dir(0.0, 0.0, 1.0)), 14.0, 20.0).Shape(), bore).Shape();
        const TopoDS_Shape pin_left = BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(-22.0, 0.0, 10.0), gp_Dir(0.0, 0.0, 1.0)), 4.0, 12.0).Shape();
        const TopoDS_Shape pin_right = BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(22.0, 0.0, 10.0), gp_Dir(0.0, 0.0, 1.0)), 4.0, 12.0).Shape();

        TopoDS_Compound assembly;
        BRep_Builder builder;
        builder.MakeCompound(assembly);
        builder.Add(assembly, base_plate);
        builder.Add(assembly, center_sleeve);
        builder.Add(assembly, pin_left);
        builder.Add(assembly, pin_right);

        // 1. BREP
        {
            std::ofstream brep_out(output_dir / L"sample_fixture_中文.brep", std::ios::binary);
            if (!brep_out) { error = "Failed to open BREP fixture output."; return false; }
            BRepTools::Write(assembly, brep_out);
            if (!brep_out) { error = "Failed to write BREP fixture."; return false; }
        }
        // 2. Named XCAF STEP assembly with distinct part colors
        {
            XcafDocument xcaf;
            const auto& doc = xcaf.document;
            Handle(XCAFDoc_ShapeTool) st = XCAFDoc_DocumentTool::ShapeTool(doc->Main());
            Handle(XCAFDoc_ColorTool) ct = XCAFDoc_DocumentTool::ColorTool(doc->Main());

            const TDF_Label asm_label = st->NewShape();
            TDataStd_Name::Set(asm_label, TCollection_ExtendedString("Flange_Assembly", Standard_True));

            auto add_part = [&](const TopoDS_Shape& shp, const char* name, double r, double g, double b) {
                const TDF_Label p = st->AddShape(shp, Standard_False);
                TDataStd_Name::Set(p, TCollection_ExtendedString(name, Standard_True));
                ct->SetColor(p, Quantity_Color(r, g, b, Quantity_TOC_RGB), XCAFDoc_ColorSurf);
                st->AddComponent(asm_label, p, TopLoc_Location());
            };
            add_part(base_plate, "Café", 0.56, 0.65, 0.76);
            add_part(center_sleeve, "Center_Sleeve", 0.72, 0.78, 0.84);
            add_part(pin_left, "Locating_Pin_Left", 0.82, 0.66, 0.42);
            add_part(pin_right, "Locating_Pin_Right", 0.82, 0.66, 0.42);
            st->UpdateAssemblies();

            STEPCAFControl_Writer writer;
            writer.SetColorMode(Standard_True);
            writer.SetNameMode(Standard_True);
            if (!writer.Transfer(doc, STEPControl_AsIs)) {
                error = "Failed to transfer XCAF assembly for STEP fixture.";
                return false;
            }
            std::ofstream step_out(output_dir / L"sample_fixture_中文.step", std::ios::binary);
            if (!step_out || writer.WriteStream(step_out) != IFSelect_RetDone) {
                error = "Failed to write STEP fixture.";
                return false;
            }
        }
        // 3. IGES
        {
            IGESControl_Controller::Init();
            IGESControl_Writer writer("MM", 0);
            writer.AddShape(assembly);
            writer.ComputeModel();
            std::ofstream iges_out(output_dir / L"sample_fixture_中文.iges", std::ios::binary);
            if (!iges_out || !writer.Write(iges_out)) {
                error = "Failed to write IGES fixture.";
                return false;
            }
        }
        return true;
    } catch (const Standard_Failure& ex) {
        error = ex.GetMessageString() ? ex.GetMessageString() : "OCCT exception generating fixtures.";
        return false;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

} // namespace pulse_cad

#else

namespace pulse_cad {

bool HasOcctSupport() noexcept { return false; }

WorkerStatus LoadOcctFile(const std::filesystem::path&, OcctFormat, CadMesh&, std::string& error) {
    error = "OpenCASCADE (OCCT) is not enabled in this build. Rebuild with OpenCASCADE to preview STEP/IGES/BREP files.";
    return WorkerStatus::OcctDisabled;
}

bool GenerateOcctTestFixtures(const std::filesystem::path&, std::string& error) {
    error = "OCCT disabled.";
    return false;
}

} // namespace pulse_cad

#endif
