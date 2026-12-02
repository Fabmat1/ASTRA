// The astrometry tools are always offered with the right risks, the adoption
// change they record can be reverted, and the orbit search is a job kind.

#include <doctest.h>

#include "ai/AiRuntime.h"
#include "ai/ToolRegistry.h"
#include "ai_test_support.h"

using namespace astra::ai;

TEST_SUITE("ai")
{

TEST_CASE("astrometry tools are registered")
{
    aitest::isolate();
    aitest::NullHost host;
    AiRuntime rt{&host};
    registerJobTools(rt);
    registerAstrometryTools(rt);
    for (const QString& n : {"run_astrometry_mcmc", "get_astrometry", "fetch_astrometry", "import_astrometry_votable",
                             "set_astrometry_transits_active", "list_astrometry_fits", "set_best_astrometry_fit",
                             "delete_astrometry_fit"})
        CHECK_MESSAGE(rt.tools()->find(n) != nullptr, n.toStdString());
    CHECK(rt.tools()->find("fetch_astrometry")->risk == Risk::Remote);
    CHECK(rt.tools()->find("delete_astrometry_fit")->risk == Risk::Destructive);
    CHECK(rt.tools()->find("set_best_astrometry_fit")->risk == Risk::Modify);
    CHECK(rt.tools()->find("get_astrometry")->risk == Risk::Read);
    CHECK(rt.reverter("best_astrometry_fit") != nullptr);
}

}  // TEST_SUITE("ai")
