#pragma once

#include "ui/element.hpp"

namespace m2test {

// Home shell fixture from the M2 plan (spec §5.2 constants): 88px safe-x,
// 516px hero, 260px posters (2:3), 360x200 landscapes, 24px gaps.
inline ui::Element makeHomeLayoutFixture() {
    using namespace ui;
    Element home;
    home.id = "home";
    home.style.flow = Flow::Column;
    home.style.padding = Insets{88, 0, 88, 0};
    home.style.gap = 24;

    Element hero;
    hero.id = "hero";
    hero.style.height = AxisSize{516};

    Element posters;
    posters.id = "posters";
    posters.style.flow = Flow::Row;
    posters.style.height = AxisSize{390};
    posters.style.gap = 24;
    for (const char* id : {"poster-a", "poster-b"}) {
        Element p;
        p.id = id;
        p.style.width = AxisSize{260};
        posters.children.push_back(std::move(p));
    }

    Element landscapes;
    landscapes.id = "landscapes";
    landscapes.style.flow = Flow::Row;
    landscapes.style.height = AxisSize{200};
    landscapes.style.gap = 24;
    for (const char* id : {"landscape-a", "landscape-b"}) {
        Element l;
        l.id = id;
        l.style.width = AxisSize{360};
        landscapes.children.push_back(std::move(l));
    }

    home.children.push_back(std::move(hero));
    home.children.push_back(std::move(posters));
    home.children.push_back(std::move(landscapes));
    return home;
}

} // namespace m2test
