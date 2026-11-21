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
#include <Poly_Polygon3D.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>
#include <Quantity_ColorRGBA.hxx>
#include <STEPCAFControl_Reader.hxx>
#include <STEPControl_Reader.hxx>
#include <STEPControl_Writer.hxx>
#include <Standard_Failure.hxx>
#include <TDF_Label.hxx>
#include <TDF_LabelSequence.hxx>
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
#include <vector>

namespace pulse_cad {
namespace {

constexpr Color4 kDefaultCadColor{0.68f, 0.75f, 0.82f, 1.0f};
constexpr Color4 kDefaultEdgeColor{0.14f, 0.17f, 0.22f, 0.85f};

std::string PathToUtf8String(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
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
};

void CollectXcafLeaves(
    const Handle(XCAFDoc_ShapeTool)& shape_tool,
    const Handle(XCAFDoc_ColorTool)& color_tool,
    const TDF_Label& label,
    const TopLoc_Location& parent_loc,
    const Color4& inherited_color,
    std::vector<PartInput>& out_parts) {
    if (label.IsNull()) return;

    const Color4 cur_color = ResolveLabelColor(color_tool, label, inherited_color);

    if (shape_tool->IsReference(label)) {
        TDF_Label ref_label;
        if (shape_tool->GetReferredShape(label, ref_label)) {
            const TopLoc_Location next_loc = parent_loc * shape_tool->GetLocation(label);
            CollectXcafLeaves(shape_tool, color_tool, ref_label, next_loc, cur_color, out_parts);
        }
        return;
    }

    if (shape_tool->IsAssembly(label)) {
        TDF_LabelSequence comps;
        shape_tool->GetComponents(label, comps);
        for (Standard_Integer i = 1; i <= comps.Length(); ++i) {
            CollectXcafLeaves(shape_tool, color_tool, comps.Value(i), parent_loc, cur_color, out_parts);
        }
        return;
    }

    TopoDS_Shape shape = shape_tool->GetShape(label);
    if (!shape.IsNull()) {
        if (!parent_loc.IsIdentity()) {
            shape = shape.Moved(parent_loc);
        }
        out_parts.push_back({shape, cur_color});
    }
}

void SplitShapeIntoExplodableParts(const TopoDS_Shape& shape, const Color4& color, std::vector<PartInput>& out_parts) {
    if (shape.IsNull()) return;

    TopTools_IndexedMapOfShape solids;
    TopExp::MapShapes(shape, TopAbs_SOLID, solids);
    if (solids.Extent() > 1) {
        for (Standard_Integer i = 1; i <= solids.Extent(); ++i) {
            out_parts.push_back({solids(i), color});
        }
        return;
    }

    TopTools_IndexedMapOfShape shells;
    TopExp::MapShapes(shape, TopAbs_SHELL, shells);
    if (shells.Extent() > 1) {
        for (Standard_Integer i = 1; i <= shells.Extent(); ++i) {
            out_parts.push_back({shells(i), color});
        }
        return;
    }

    // Single solid / single shell: split by faces (if reasonable count) so Exploded View still works smoothly.
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    if (faces.Extent() > 1 && faces.Extent() <= 256) {
        for (Standard_Integer i = 1; i <= faces.Extent(); ++i) {
            out_parts.push_back({faces(i), color});
        }
        return;
    }

    out_parts.push_back({shape, color});
}

void AppendPartGeometry(
    const TopoDS_Shape& part_shape,
    const Color4& part_default_color,
    const Handle(XCAFDoc_ColorTool)& color_tool,
    double linear_deflection,
    CadMesh& out_mesh) {
    CadPart part{};
    part.index_start = static_cast<uint32_t>(out_mesh.indices.size());
    part.edge_start = static_cast<uint32_t>(out_mesh.edge_vertices.size());

    const Color4 root_color = ResolveShapeColor(color_tool, part_shape, part_default_color);

    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(part_shape, TopAbs_FACE, faces);
    out_mesh.face_count += static_cast<uint32_t>(faces.Extent());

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
    TopExp::MapShapesAndAncestors(part_shape, TopAbs_EDGE, TopAbs_FACE, edge_to_faces);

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
            continue;
        }

        try {
            BRepAdaptor_Curve curve(edge);
            GCPnts_QuasiUniformDeflection sampler(curve, linear_deflection * 2.0);
            if (sampler.IsDone() && sampler.NbPoints() >= 2) {
                for (Standard_Integer i = 1; i < sampler.NbPoints(); ++i) {
                    const gp_Pnt a = sampler.Value(i);
                    const gp_Pnt b = sampler.Value(i + 1);
                    out_mesh.edge_vertices.push_back({static_cast<float>(a.X()), static_cast<float>(a.Y()), static_cast<float>(a.Z()),
                        kDefaultEdgeColor.r, kDefaultEdgeColor.g, kDefaultEdgeColor.b, kDefaultEdgeColor.a});
                    out_mesh.edge_vertices.push_back({static_cast<float>(b.X()), static_cast<float>(b.Y()), static_cast<float>(b.Z()),
                        kDefaultEdgeColor.r, kDefaultEdgeColor.g, kDefaultEdgeColor.b, kDefaultEdgeColor.a});
                }
            }
        } catch (...) {
        }
    }

    part.index_count = static_cast<uint32_t>(out_mesh.indices.size()) - part.index_start;
    part.edge_count = static_cast<uint32_t>(out_mesh.edge_vertices.size()) - part.edge_start;
    if (part.index_count > 0) {
        out_mesh.parts.push_back(part);
    }
}

void TessellateParts(
    const std::vector<PartInput>& raw_parts,
    const Handle(XCAFDoc_ColorTool)& color_tool,
    CadMesh& out_mesh) {
    if (raw_parts.empty()) return;

    // Expand single-leaf compounds into solids/shells/faces so Exploded View always has meaningful parts.
    std::vector<PartInput> parts;
    if (raw_parts.size() == 1u) {
        SplitShapeIntoExplodableParts(raw_parts[0].shape, raw_parts[0].default_color, parts);
    } else {
        parts = raw_parts;
    }

    // Build a temporary compound to compute overall bounding box & adaptive tessellation deflection.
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

    const double linear_deflection = (std::clamp)(diag * 0.0025, 1e-4, 5.0);
    const double angular_deflection = 0.35;
    BRepMesh_IncrementalMesh mesher(whole, linear_deflection, Standard_False, angular_deflection, Standard_True);
    mesher.Perform();

    for (const auto& p : parts) {
        if (!p.shape.IsNull()) {
            AppendPartGeometry(p.shape, p.default_color, color_tool, linear_deflection, out_mesh);
        }
    }

    out_mesh.solid_count = static_cast<uint32_t>(out_mesh.parts.size());
    out_mesh.FinalizeExplodeVectors();
}

void ExtractXcafDocument(const Handle(TDocStd_Document)& doc, CadMesh& out_mesh) {
    Handle(XCAFDoc_ShapeTool) shape_tool = XCAFDoc_DocumentTool::ShapeTool(doc->Main());
    Handle(XCAFDoc_ColorTool) color_tool = XCAFDoc_DocumentTool::ColorTool(doc->Main());
    TDF_LabelSequence free_shapes;
    shape_tool->GetFreeShapes(free_shapes);
    std::vector<PartInput> parts;
    for (Standard_Integer i = 1; i <= free_shapes.Length(); ++i) {
        CollectXcafLeaves(shape_tool, color_tool, free_shapes.Value(i), TopLoc_Location(), kDefaultCadColor, parts);
    }
    TessellateParts(parts, color_tool, out_mesh);
}

} // namespace

bool HasOcctSupport() noexcept { return true; }

WorkerStatus LoadOcctFile(const std::filesystem::path& path, OcctFormat format, CadMesh& out_mesh, std::string& error) {
    out_mesh = {};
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
            std::vector<PartInput> single{{shape, kDefaultCadColor}};
            TessellateParts(single, Handle(XCAFDoc_ColorTool)(), out_mesh);
            return out_mesh.Empty() ? WorkerStatus::EmptyGeometry : WorkerStatus::Ok;
        }

        if (format == OcctFormat::Step) {
            out_mesh.format = "STEP";
            Handle(TDocStd_Document) doc;
            Handle(XCAFApp_Application) app = XCAFApp_Application::GetApplication();
            app->NewDocument("MDTV-XCAF", doc);

            STEPCAFControl_Reader caf_reader;
            caf_reader.SetColorMode(Standard_True);
            caf_reader.SetNameMode(Standard_False);
            caf_reader.SetLayerMode(Standard_False);

            std::ifstream stream(path, std::ios::binary);
            if (!stream) {
                error = "Failed to open STEP file.";
                return WorkerStatus::LoadFailed;
            }
            const std::string utf8_name = PathToUtf8String(path.filename());
            if (caf_reader.ReadStream(utf8_name.c_str(), stream) == IFSelect_RetDone && caf_reader.Transfer(doc)) {
                ExtractXcafDocument(doc, out_mesh);
                if (!out_mesh.Empty()) {
                    return WorkerStatus::Ok;
                }
            }

            stream.clear();
            stream.seekg(0, std::ios::beg);
            STEPControl_Reader reader;
            if (reader.ReadStream(utf8_name.c_str(), stream) != IFSelect_RetDone) {
                error = "Failed to parse STEP file.";
                return WorkerStatus::LoadFailed;
            }
            reader.TransferRoots();
            std::vector<PartInput> single{{reader.OneShape(), kDefaultCadColor}};
            TessellateParts(single, Handle(XCAFDoc_ColorTool)(), out_mesh);
            return out_mesh.Empty() ? WorkerStatus::EmptyGeometry : WorkerStatus::Ok;
        }

        if (format == OcctFormat::Iges) {
            out_mesh.format = "IGES";
            const std::string utf8_path = PathToUtf8String(path);
            Handle(TDocStd_Document) doc;
            Handle(XCAFApp_Application) app = XCAFApp_Application::GetApplication();
            app->NewDocument("MDTV-XCAF", doc);

            IGESCAFControl_Reader caf_reader;
            caf_reader.SetColorMode(Standard_True);
            caf_reader.SetNameMode(Standard_False);
            caf_reader.SetLayerMode(Standard_False);
            if (caf_reader.ReadFile(utf8_path.c_str()) == IFSelect_RetDone && caf_reader.Transfer(doc)) {
                ExtractXcafDocument(doc, out_mesh);
                if (!out_mesh.Empty()) {
                    return WorkerStatus::Ok;
                }
            }

            IGESControl_Reader reader;
            if (reader.ReadFile(utf8_path.c_str()) != IFSelect_RetDone) {
                error = "Failed to parse IGES file.";
                return WorkerStatus::LoadFailed;
            }
            reader.TransferRoots();
            std::vector<PartInput> single{{reader.OneShape(), kDefaultCadColor}};
            TessellateParts(single, Handle(XCAFDoc_ColorTool)(), out_mesh);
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
        // Multi-part mechanical assembly (4 distinct solids) to test both normal and exploded views!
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
            if (!brep_out) {
                error = "Failed to open BREP fixture output.";
                return false;
            }
            BRepTools::Write(assembly, brep_out);
            if (!brep_out) {
                error = "Failed to write BREP fixture.";
                return false;
            }
        }
        // 2. STEP
        {
            STEPControl_Writer writer;
            if (writer.Transfer(assembly, STEPControl_AsIs) != IFSelect_RetDone) {
                error = "Failed to transfer assembly for STEP fixture.";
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
