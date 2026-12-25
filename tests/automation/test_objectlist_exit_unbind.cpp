// Port of OrcaSlicer #18370: ~ObjectList() must drop the EDITING_DONE handler before the
// wxDataViewCtrl base destructor can emit it. ObjectList needs a live GUI_App, so this case
// reads the destructor in the source rather than constructing the control.
#include <catch2/catch.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/fstream.hpp>

#include <sstream>
#include <string>

TEST_CASE("ObjectList destructor unbinds EDITING_DONE", "[ObjectList]")
{
#ifdef EDGE_SOURCE_DIR
    const boost::filesystem::path path =
        boost::filesystem::path(EDGE_SOURCE_DIR) / "src" / "slic3r" / "GUI" / "GUI_ObjectList.cpp";
    REQUIRE(boost::filesystem::is_regular_file(path));

    boost::nowide::ifstream in(path.string().c_str());
    REQUIRE(in.good());
    std::ostringstream buf;
    buf << in.rdbuf();
    const std::string src = buf.str();

    const std::string dtor = "ObjectList::~ObjectList()";
    const auto        dtor_pos = src.find(dtor);
    REQUIRE(dtor_pos != std::string::npos);

    const auto body_open = src.find('{', dtor_pos);
    REQUIRE(body_open != std::string::npos);
    const auto next_fn = src.find("void ObjectList::set_min_height()", body_open);
    REQUIRE(next_fn != std::string::npos);
    const std::string body = src.substr(body_open, next_fn - body_open);

    const std::string unbind = "Unbind(wxEVT_DATAVIEW_ITEM_EDITING_DONE, &ObjectList::OnEditingDone, this);";
    const auto        unbind_pos = body.find(unbind);
    REQUIRE(unbind_pos != std::string::npos);

    const auto decref_pos = body.find("m_objects_model->DecRef()");
    REQUIRE(decref_pos != std::string::npos);
    REQUIRE(unbind_pos < decref_pos);
#else
    FAIL("EDGE_SOURCE_DIR is not set");
#endif
}
