#include "lexicon.h"

#include <string.h>

#include "b1u/scene.h"

#define C(w, r, g, b) {w, L_COLOR, 0, r, g, b}
#define S(w, sh) {w, L_SHAPE, sh, 0, 0, 0}
#define K(w, c) {w, L_COMP, c, 0, 0, 0}
#define M(w, m) {w, L_MAT, m, 0, 0, 0}
#define SKY(w, k) {w, L_SKY, k, 0, 0, 0}
#define TER(w, k) {w, L_TER, k, 0, 0, 0}
#define STY(w, k) {w, L_STYLE, k, 0, 0, 0}
#define CAM(w, k) {w, L_CAM, k, 0, 0, 0}
#define WX(w, k) {w, L_WX, k, 0, 0, 0}
#define MOOD(w, k) {w, L_MOOD, k, 0, 0, 0}
#define AN(w, k) {w, L_ANIM, k, 0, 0, 0}
#define NUM(w, n) {w, L_NUM, n, 0, 0, 0}
#define SZ(w, s) {w, L_SIZE, 0, s, 0, 0}
#define ST(w) {w, L_STOP, 0, 0, 0, 0}
#define ADJ(w) {w, L_ADJ, 0, 0, 0, 0}

static const b1u_lex LEX[] = {
    /* world grammar: a = 0 season (f0 = B1U_SEASON_*), 1 biome (f0 = B1U_BIOME_*) */
    {"spring", L_WORLD, 0, 1, 0, 0}, {"springtime", L_WORLD, 0, 1, 0, 0}, {"sakura", L_WORLD, 0, 1, 0, 0},
    {"cherry", L_WORLD, 0, 1, 0, 0}, {"cherry-blossom", L_WORLD, 0, 1, 0, 0}, {"cherry-blossoms", L_WORLD, 0, 1, 0, 0},
    {"blossoms", L_WORLD, 0, 1, 0, 0}, {"blooming", L_WORLD, 0, 1, 0, 0},
    {"summer", L_WORLD, 0, 0, 0, 0}, {"summertime", L_WORLD, 0, 0, 0, 0},
    {"autumn", L_WORLD, 0, 2, 0, 0}, {"autumnal", L_WORLD, 0, 2, 0, 0}, {"fall", L_WORLD, 0, 2, 0, 0},
    {"maple", L_WORLD, 0, 2, 0, 0}, {"momiji", L_WORLD, 0, 2, 0, 0},
    {"lakeside", L_WORLD, 1, 3, 0, 0}, {"shore", L_WORLD, 1, 3, 0, 0}, {"shoreline", L_WORLD, 1, 3, 0, 0},
    {"waterside", L_WORLD, 1, 3, 0, 0}, {"nature", L_WORLD, 1, -1, 0, 0}, {"outdoors", L_WORLD, 1, -1, 0, 0},
    {"wilderness", L_WORLD, 1, 1, 0, 0},
    /* ---------------- colours (sRGB) ---------------- */
    C("red", 0.85f, 0.12f, 0.1f), C("crimson", 0.75f, 0.06f, 0.15f), C("scarlet", 0.95f, 0.15f, 0.05f),
    C("maroon", 0.45f, 0.05f, 0.08f), C("pink", 0.98f, 0.62f, 0.75f), C("rose", 0.95f, 0.45f, 0.58f),
    C("magenta", 0.9f, 0.1f, 0.7f), C("fuchsia", 0.95f, 0.2f, 0.75f), C("orange", 0.98f, 0.5f, 0.08f),
    C("amber", 1.0f, 0.72f, 0.1f), C("peach", 1.0f, 0.78f, 0.62f), C("coral", 1.0f, 0.5f, 0.42f),
    C("salmon", 0.98f, 0.55f, 0.45f), C("yellow", 0.98f, 0.86f, 0.12f), C("lemon", 1.0f, 0.95f, 0.4f),
    C("mustard", 0.85f, 0.68f, 0.12f), C("cream", 0.96f, 0.93f, 0.84f), C("beige", 0.88f, 0.8f, 0.66f),
    C("tan", 0.82f, 0.68f, 0.5f), C("brown", 0.45f, 0.28f, 0.15f), C("chocolate", 0.36f, 0.2f, 0.1f),
    C("green", 0.2f, 0.65f, 0.25f), C("lime", 0.6f, 0.9f, 0.2f), C("emerald", 0.05f, 0.6f, 0.38f),
    C("forest-green", 0.12f, 0.35f, 0.15f), C("olive", 0.45f, 0.48f, 0.18f), C("mint", 0.62f, 0.9f, 0.78f),
    C("sage", 0.6f, 0.7f, 0.56f), C("teal", 0.05f, 0.55f, 0.55f), C("turquoise", 0.2f, 0.82f, 0.78f),
    C("cyan", 0.1f, 0.85f, 0.95f), C("aqua", 0.3f, 0.9f, 0.9f), C("blue", 0.12f, 0.32f, 0.85f),
    C("navy", 0.05f, 0.08f, 0.32f), C("cobalt", 0.0f, 0.28f, 0.67f), C("azure", 0.2f, 0.55f, 0.98f),
    C("sky-blue", 0.5f, 0.75f, 0.95f), C("indigo", 0.25f, 0.12f, 0.55f), C("purple", 0.5f, 0.18f, 0.7f),
    C("violet", 0.6f, 0.35f, 0.9f), C("lavender", 0.75f, 0.68f, 0.95f), C("lilac", 0.8f, 0.65f, 0.88f),
    C("plum", 0.5f, 0.2f, 0.45f), C("white", 0.95f, 0.95f, 0.95f), C("ivory", 0.98f, 0.96f, 0.88f),
    C("black", 0.03f, 0.03f, 0.035f), C("gray", 0.5f, 0.5f, 0.52f), C("grey", 0.5f, 0.5f, 0.52f),
    C("charcoal", 0.18f, 0.18f, 0.2f), C("slate", 0.38f, 0.43f, 0.5f), C("silvery", 0.75f, 0.76f, 0.8f),
    C("golden", 0.95f, 0.72f, 0.25f), C("rust", 0.65f, 0.28f, 0.1f), C("ochre", 0.8f, 0.55f, 0.15f),
    C("vermilion", 0.89f, 0.26f, 0.2f), C("sakura", 1.0f, 0.75f, 0.82f), C("matcha", 0.55f, 0.7f, 0.35f),
    C("sepia", 0.6f, 0.45f, 0.3f), C("pastel", 0.85f, 0.8f, 0.92f), C("neon-green", 0.3f, 1.0f, 0.3f),
    C("neon-pink", 1.0f, 0.2f, 0.7f), C("ruby", 0.75f, 0.05f, 0.2f), C("sapphire", 0.06f, 0.2f, 0.7f),
    C("amethyst", 0.6f, 0.4f, 0.8f), C("cerulean", 0.0f, 0.48f, 0.65f), C("burgundy", 0.5f, 0.0f, 0.13f),
    C("khaki", 0.76f, 0.69f, 0.5f), C("periwinkle", 0.8f, 0.8f, 1.0f),

    /* ---------------- primitive shapes ---------------- */
    S("sphere", B1U_SH_SPHERE), S("ball", B1U_SH_SPHERE), S("orb", B1U_SH_SPHERE), S("globe", B1U_SH_SPHERE),
    S("bubble", B1U_SH_SPHERE), S("pearl", B1U_SH_SPHERE), S("marble", B1U_SH_SPHERE), S("egg", B1U_SH_SPHERE),
    S("cube", B1U_SH_BOX), S("box", B1U_SH_BOX), S("block", B1U_SH_BOX), S("crate", B1U_SH_BOX),
    S("brick", B1U_SH_BOX), S("dice", B1U_SH_BOX), S("die", B1U_SH_BOX), S("slab", B1U_SH_BOX),
    S("torus", B1U_SH_TORUS), S("ring", B1U_SH_TORUS), S("donut", B1U_SH_TORUS), S("doughnut", B1U_SH_TORUS),
    S("halo", B1U_SH_TORUS), S("hoop", B1U_SH_TORUS), S("cylinder", B1U_SH_CYLINDER), S("column", B1U_SH_CYLINDER),
    S("pillar", B1U_SH_CYLINDER), S("drum", B1U_SH_CYLINDER), S("tube", B1U_SH_CYLINDER),
    S("capsule", B1U_SH_CAPSULE), S("pill", B1U_SH_CAPSULE), S("cone", B1U_SH_CONE), S("spike", B1U_SH_CONE),
    S("pyramid", B1U_SH_PYRAMID), S("octahedron", B1U_SH_OCTA), S("diamond", B1U_SH_OCTA), S("gem", B1U_SH_OCTA),
    S("jewel", B1U_SH_OCTA), S("rock", B1U_SH_ROCK), S("stone", B1U_SH_ROCK), S("boulder", B1U_SH_ROCK),
    S("asteroid", B1U_SH_ROCK), S("dome", B1U_SH_HALFSPHERE), S("igloo", B1U_SH_HALFSPHERE),

    /* ---------------- composites ---------------- */
    K("tree", C_TREE), K("oak", C_TREE), K("bush", C_TREE), K("pine", C_PINE), K("fir", C_PINE), K("spruce", C_PINE),
    K("christmas-tree", C_PINE), K("palm", C_PALM), K("house", C_HOUSE), K("cottage", C_HOUSE), K("cabin", C_HOUSE),
    K("hut", C_HOUSE), K("home", C_HOUSE), K("tower", C_TOWER), K("skyscraper", C_TOWER), K("spire", C_TOWER),
    K("castle", C_CASTLE), K("fortress", C_CASTLE), K("palace", C_CASTLE), K("torii", C_TORII), K("gate", C_TORII),
    K("shrine", C_TORII), K("lighthouse", C_LIGHTHOUSE), K("city", C_CITY), K("skyline", C_CITY),
    K("town", C_CITY), K("metropolis", C_CITY), K("buildings", C_CITY), K("building", C_TOWER),
    K("downtown", C_CITY), K("forest", C_FOREST), K("woods", C_FOREST), K("jungle", C_FOREST), K("grove", C_FOREST),
    K("snowman", C_SNOWMAN), K("mushroom", C_MUSHROOM), K("toadstool", C_MUSHROOM), K("planet", C_PLANET),
    K("saturn", C_PLANET), K("robot", C_ROBOT), K("mech", C_ROBOT), K("android", C_ROBOT), K("arch", C_ARCH),
    K("archway", C_ARCH), K("portal", C_ARCH), K("doorway", C_ARCH), K("pillars", C_PILLARS), K("colonnade", C_PILLARS),
    K("ruins", C_PILLARS), K("crystals", C_CRYSTALS), K("crystal", C_CRYSTALS), K("rocks", C_ROCKS),
    K("stones", C_ROCKS), K("lantern", C_LANTERN), K("lamp", C_LANTERN), K("car", C_CAR), K("truck", C_CAR),
    K("vehicle", C_CAR), K("boat", C_BOAT), K("ship", C_BOAT), K("sailboat", C_BOAT), K("pyramids", C_PYRAMIDS),
    K("sculpture", C_SCULPTURE), K("statue", C_SCULPTURE), K("artifact", C_SCULPTURE), K("totem", C_SCULPTURE),
    K("pagoda", C_PAGODA), K("temple", C_PAGODA), K("monolith", C_MONOLITH), K("obelisk", C_MONOLITH),
    K("spiral", C_SPIRAL), K("helix", C_SPIRAL), K("dna", C_SPIRAL), K("flower", C_FLOWER), K("blossom", C_FLOWER),
    K("table", C_TABLE), K("bridge", C_BRIDGE), K("windmill", C_WINDMILL), K("moon", C_MOON), K("stairs", C_STAIRS),
    K("staircase", C_STAIRS), K("steps", C_STAIRS),
    K("road", C_ROAD), K("street", C_ROAD), K("highway", C_ROAD), K("path", C_ROAD), K("runway", C_ROAD),

    /* ---------------- materials ---------------- */
    M("gold", M_GOLD), M("silver", M_SILVER), M("chrome", M_CHROME), M("mirror", M_CHROME), M("copper", M_COPPER),
    M("bronze", M_BRONZE), M("metal", M_METAL), M("metallic", M_METAL), M("steel", M_METAL), M("iron", M_METAL),
    M("glass", M_GLASS), M("transparent", M_GLASS), M("ice", M_ICE), M("frozen", M_ICE), M("icy", M_ICE),
    M("stone-made", M_STONE), M("granite", M_STONE), M("marble-made", M_MARBLE), M("marbled", M_MARBLE),
    M("wood", M_WOOD), M("wooden", M_WOOD), M("plastic", M_PLASTIC), M("rubber", M_RUBBER), M("ceramic", M_CERAMIC),
    M("porcelain", M_CERAMIC), M("glowing", M_GLOW), M("glow", M_GLOW), M("luminous", M_GLOW), M("radiant", M_GLOW),
    M("neon", M_NEON), M("lava", M_LAVA), M("molten", M_LAVA), M("magma", M_LAVA), M("fire", M_LAVA),
    M("fiery", M_LAVA), M("crystalline", M_CRYSTAL), M("checkered", M_CHECKER), M("checker", M_CHECKER),
    M("striped", M_STRIPED), M("stripes", M_STRIPED), M("grid", M_GRID), M("concrete", M_CONCRETE),
    M("velvet", M_VELVET), M("paper", M_PAPER), M("matte", M_MATTE), M("glossy", M_GLOSSY), M("shiny", M_GLOSSY),
    M("polished", M_GLOSSY), M("rusty", M_RUSTY), M("jade", M_JADE), M("pearlescent", M_PEARL),

    /* ---------------- sky / time ---------------- */
    SKY("day", B1U_SKY_DAY), SKY("daytime", B1U_SKY_DAY), SKY("noon", B1U_SKY_DAY), SKY("sunny", B1U_SKY_DAY),
    SKY("morning", B1U_SKY_DAWN), SKY("dawn", B1U_SKY_DAWN), SKY("sunrise", B1U_SKY_DAWN),
    SKY("sunset", B1U_SKY_SUNSET), SKY("dusk", B1U_SKY_SUNSET), SKY("evening", B1U_SKY_SUNSET),
    SKY("golden-hour", B1U_SKY_SUNSET), SKY("twilight", B1U_SKY_SUNSET), SKY("night", B1U_SKY_NIGHT),
    SKY("nighttime", B1U_SKY_NIGHT), SKY("midnight", B1U_SKY_NIGHT), SKY("moonlight", B1U_SKY_NIGHT),
    SKY("moonlit", B1U_SKY_NIGHT), SKY("starry", B1U_SKY_NIGHT), SKY("stars", B1U_SKY_NIGHT),
    SKY("overcast", B1U_SKY_OVERCAST), SKY("gloomy", B1U_SKY_OVERCAST), SKY("grey-sky", B1U_SKY_OVERCAST),
    SKY("studio", B1U_SKY_STUDIO), SKY("product", B1U_SKY_STUDIO), SKY("showroom", B1U_SKY_STUDIO),
    SKY("storm", B1U_SKY_STORM), SKY("stormy", B1U_SKY_STORM), SKY("thunderstorm", B1U_SKY_STORM),
    {"space", L_SPACE, 0, 0, 0, 0}, {"outer-space", L_SPACE, 0, 0, 0, 0}, {"cosmos", L_SPACE, 0, 0, 0, 0},
    {"cosmic", L_SPACE, 0, 0, 0, 0}, {"galaxy", L_SPACE, 0, 0, 0, 0}, {"nebula", L_SPACE, 0, 0, 0, 0},
    {"universe", L_SPACE, 0, 0, 0, 0}, {"orbital", L_SPACE, 0, 0, 0, 0},
    {"aurora", L_SKY, B1U_SKY_NIGHT, 1, 0, 0}, {"northern-lights", L_SKY, B1U_SKY_NIGHT, 1, 0, 0},
    {"clouds", L_CLOUD, 0, 0.6f, 0, 0}, {"cloudy", L_CLOUD, 0, 0.75f, 0, 0}, {"clear", L_CLOUD, 0, 0.05f, 0, 0},
    {"fluffy", L_CLOUD, 0, 0.55f, 0, 0},

    /* ---------------- terrain / water ---------------- */
    TER("hills", B1U_TER_HILLS), TER("hill", B1U_TER_HILLS), TER("meadow", B1U_TER_HILLS),
    TER("field", B1U_TER_HILLS), TER("fields", B1U_TER_HILLS), TER("valley", B1U_TER_HILLS),
    TER("countryside", B1U_TER_HILLS), TER("landscape", B1U_TER_HILLS), TER("grassland", B1U_TER_HILLS),
    TER("plains", B1U_TER_PLANE), TER("ground", B1U_TER_PLANE), TER("floor", B1U_TER_PLANE),
    TER("mountains", B1U_TER_MOUNTAINS), TER("mountain", B1U_TER_MOUNTAINS), TER("peaks", B1U_TER_MOUNTAINS),
    TER("alps", B1U_TER_MOUNTAINS), TER("cliffs", B1U_TER_MOUNTAINS), TER("canyon", B1U_TER_MOUNTAINS),
    TER("desert", B1U_TER_DUNES), TER("dunes", B1U_TER_DUNES), TER("sahara", B1U_TER_DUNES),
    TER("sand", B1U_TER_DUNES), TER("islands", B1U_TER_ISLANDS), TER("island", B1U_TER_ISLANDS),
    TER("archipelago", B1U_TER_ISLANDS), TER("beach", B1U_TER_ISLANDS), TER("coast", B1U_TER_ISLANDS),
    {"ocean", L_WATER, 1, 0, 0, 0}, {"sea", L_WATER, 1, 0, 0, 0}, {"lake", L_WATER, 2, 0, 0, 0},
    {"water", L_WATER, 2, 0, 0, 0}, {"river", L_WATER, 2, 0, 0, 0}, {"pond", L_WATER, 2, 0, 0, 0},
    {"waves", L_WATER, 1, 0, 0, 0}, {"reflection", L_WATER, 2, 0, 0, 0}, {"reflections", L_WATER, 2, 0, 0, 0},
    {"snowy", L_SNOW, 0, 0, 0, 0}, {"winter", L_SNOW, 0, 0, 0, 0}, {"arctic", L_SNOW, 0, 0, 0, 0},
    {"tundra", L_SNOW, 0, 0, 0, 0},

    /* ---------------- styles ---------------- */
    STY("anime", B1U_STYLE_CEL), STY("cel", B1U_STYLE_CEL), STY("cel-shaded", B1U_STYLE_CEL),
    STY("cartoon", B1U_STYLE_CEL), STY("toon", B1U_STYLE_CEL), STY("manga", B1U_STYLE_CEL),
    STY("comic", B1U_STYLE_CEL), STY("2.5d", B1U_STYLE_CEL), STY("hand-drawn", B1U_STYLE_CEL),
    STY("kagenashi", B1U_STYLE_CEL), STY("flat", B1U_STYLE_FLAT), STY("vector", B1U_STYLE_FLAT),
    STY("low-poly", B1U_STYLE_FLAT), STY("lowpoly", B1U_STYLE_FLAT), STY("ink", B1U_STYLE_INK),
    STY("sumi-e", B1U_STYLE_INK), STY("sketch", B1U_STYLE_INK), STY("drawing", B1U_STYLE_INK),
    STY("pencil", B1U_STYLE_INK), STY("woodblock", B1U_STYLE_INK), STY("ukiyo-e", B1U_STYLE_INK),
    STY("pixel", B1U_STYLE_PIXEL), STY("pixel-art", B1U_STYLE_PIXEL), STY("8-bit", B1U_STYLE_PIXEL),
    STY("16-bit", B1U_STYLE_PIXEL), STY("retro", B1U_STYLE_PIXEL), STY("watercolor", B1U_STYLE_PAINT),
    STY("watercolour", B1U_STYLE_PAINT), STY("painterly", B1U_STYLE_PAINT), STY("painting", B1U_STYLE_PAINT),
    STY("oil", B1U_STYLE_PAINT), STY("impressionist", B1U_STYLE_PAINT), STY("gouache", B1U_STYLE_PAINT),
    STY("impasto", B1U_STYLE_PAINT), STY("brushstrokes", B1U_STYLE_PAINT), STY("oil-painting", B1U_STYLE_PAINT),
    STY("35mm", B1U_STYLE_SOFT), STY("16mm", B1U_STYLE_SOFT), STY("celluloid", B1U_STYLE_SOFT),
    STY("film-grain", B1U_STYLE_SOFT), STY("filmic", B1U_STYLE_SOFT),
    STY("graphite", B1U_STYLE_INK), STY("hatching", B1U_STYLE_INK), STY("sketched", B1U_STYLE_INK),
    STY("cyberpunk", B1U_STYLE_NEON), STY("synthwave", B1U_STYLE_NEON), STY("vaporwave", B1U_STYLE_NEON),
    STY("outrun", B1U_STYLE_NEON), STY("tron", B1U_STYLE_NEON), STY("blueprint", B1U_STYLE_BLUEPRINT),
    STY("wireframe", B1U_STYLE_BLUEPRINT), STY("schematic", B1U_STYLE_BLUEPRINT), STY("technical", B1U_STYLE_BLUEPRINT),
    STY("noir", B1U_STYLE_NOIR), STY("monochrome", B1U_STYLE_NOIR), STY("black-and-white", B1U_STYLE_NOIR),
    STY("grayscale", B1U_STYLE_NOIR), STY("pastel-style", B1U_STYLE_PASTEL), STY("soft", B1U_STYLE_PASTEL),
    STY("kawaii", B1U_STYLE_PASTEL), STY("realistic", B1U_STYLE_SOFT), STY("photorealistic", B1U_STYLE_SOFT),
    STY("cinematic", B1U_STYLE_SOFT), STY("film", B1U_STYLE_SOFT), STY("3d", B1U_STYLE_SOFT),
    STY("render", B1U_STYLE_SOFT),

    /* ---------------- camera ---------------- */
    CAM("orbit", B1U_CAM_ORBIT), CAM("orbiting", B1U_CAM_ORBIT), CAM("turntable", B1U_CAM_ORBIT),
    CAM("circling", B1U_CAM_ORBIT), CAM("around", B1U_CAM_ORBIT), CAM("dolly", B1U_CAM_DOLLY),
    CAM("push-in", B1U_CAM_DOLLY), CAM("zoom", B1U_CAM_DOLLY), CAM("approaching", B1U_CAM_DOLLY),
    CAM("pan", B1U_CAM_PAN), CAM("panning", B1U_CAM_PAN), CAM("crane", B1U_CAM_CRANE), CAM("rising", B1U_CAM_CRANE),
    CAM("ascending", B1U_CAM_CRANE), CAM("flyover", B1U_CAM_FLY), CAM("flythrough", B1U_CAM_FLY),
    CAM("flying", B1U_CAM_FLY), CAM("fly", B1U_CAM_FLY), CAM("drone", B1U_CAM_FLY), CAM("soaring", B1U_CAM_FLY),
    CAM("handheld", B1U_CAM_HANDHELD), CAM("shaky", B1U_CAM_HANDHELD), CAM("static", B1U_CAM_STATIC),
    CAM("still", B1U_CAM_STATIC), CAM("locked", B1U_CAM_STATIC),
    {"close-up", L_ARRANGE, 100, 0.55f, 0, 0}, {"closeup", L_ARRANGE, 100, 0.55f, 0, 0},
    {"macro", L_ARRANGE, 100, 0.45f, 0, 0}, {"wide", L_ARRANGE, 100, 1.5f, 0, 0},
    {"panorama", L_ARRANGE, 100, 1.8f, 0, 0}, {"panoramic", L_ARRANGE, 100, 1.8f, 0, 0},
    {"aerial", L_ARRANGE, 101, 55, 0, 0}, {"birds-eye", L_ARRANGE, 101, 65, 0, 0},
    {"top-down", L_ARRANGE, 101, 80, 0, 0}, {"overhead", L_ARRANGE, 101, 70, 0, 0},
    {"low-angle", L_ARRANGE, 101, 4, 0, 0}, {"worms-eye", L_ARRANGE, 101, 1, 0, 0},
    {"isometric", L_ARRANGE, 101, 35, 0, 0}, {"row", L_ARRANGE, ARR_ROW, 0, 0, 0},
    {"line", L_ARRANGE, ARR_ROW, 0, 0, 0}, {"circle", L_ARRANGE, ARR_CIRCLE, 0, 0, 0},
    {"ring-of", L_ARRANGE, ARR_CIRCLE, 0, 0, 0}, {"stacked", L_ARRANGE, ARR_STACK, 0, 0, 0},
    {"stack", L_ARRANGE, ARR_STACK, 0, 0, 0}, {"tower-of", L_ARRANGE, ARR_STACK, 0, 0, 0},
    {"grid-of", L_ARRANGE, ARR_GRID, 0, 0, 0}, {"scattered", L_ARRANGE, ARR_SCATTER, 0, 0, 0},
    {"random", L_ARRANGE, ARR_SCATTER, 0, 0, 0},

    /* ---------------- weather ---------------- */
    WX("rain", B1U_WX_RAIN), WX("rainy", B1U_WX_RAIN), WX("raining", B1U_WX_RAIN), WX("drizzle", B1U_WX_RAIN),
    WX("snow", B1U_WX_SNOW), WX("snowing", B1U_WX_SNOW), WX("snowfall", B1U_WX_SNOW), WX("blizzard", B1U_WX_SNOW),
    WX("embers", B1U_WX_EMBERS), WX("sparks", B1U_WX_EMBERS), WX("ash", B1U_WX_EMBERS), WX("fireflies", B1U_WX_EMBERS),
    WX("petals", B1U_WX_PETALS), WX("cherry-blossoms", B1U_WX_PETALS), WX("leaves", B1U_WX_PETALS),
    {"fog", L_FOG, 0, 0.028f, 0, 0}, {"foggy", L_FOG, 0, 0.032f, 0, 0}, {"mist", L_FOG, 0, 0.02f, 0, 0},
    {"misty", L_FOG, 0, 0.022f, 0, 0}, {"haze", L_FOG, 0, 0.012f, 0, 0}, {"hazy", L_FOG, 0, 0.012f, 0, 0},
    {"smoky", L_FOG, 0, 0.03f, 0, 0}, {"atmospheric", L_FOG, 0, 0.01f, 0, 0}, {"volumetric", L_FOG, 0, 0.016f, 0, 0},

    /* ---------------- mood ---------------- */
    MOOD("calm", MOOD_CALM), MOOD("serene", MOOD_CALM), MOOD("peaceful", MOOD_CALM), MOOD("tranquil", MOOD_CALM),
    MOOD("quiet", MOOD_CALM), MOOD("zen", MOOD_CALM), MOOD("relaxing", MOOD_CALM), MOOD("dramatic", MOOD_DRAMATIC),
    MOOD("intense", MOOD_DRAMATIC), MOOD("dark", MOOD_DARK), MOOD("moody", MOOD_DARK), MOOD("ominous", MOOD_DARK),
    MOOD("sinister", MOOD_DARK), MOOD("cheerful", MOOD_CHEERFUL), MOOD("happy", MOOD_CHEERFUL),
    MOOD("bright", MOOD_CHEERFUL), MOOD("playful", MOOD_CHEERFUL), MOOD("vibrant", MOOD_CHEERFUL),
    MOOD("colorful", MOOD_CHEERFUL), MOOD("colourful", MOOD_CHEERFUL), MOOD("mysterious", MOOD_MYSTERIOUS),
    MOOD("mystical", MOOD_MYSTERIOUS), MOOD("magical", MOOD_MYSTERIOUS), MOOD("enchanted", MOOD_MYSTERIOUS),
    MOOD("dreamy", MOOD_DREAMY), MOOD("dreamlike", MOOD_DREAMY), MOOD("surreal", MOOD_DREAMY),
    MOOD("ethereal", MOOD_DREAMY), MOOD("eerie", MOOD_EERIE), MOOD("creepy", MOOD_EERIE), MOOD("haunted", MOOD_EERIE),
    MOOD("spooky", MOOD_EERIE), MOOD("horror", MOOD_EERIE), MOOD("epic", MOOD_EPIC), MOOD("majestic", MOOD_EPIC),
    MOOD("grand", MOOD_EPIC), MOOD("heroic", MOOD_EPIC), MOOD("cozy", MOOD_COZY), MOOD("warm", MOOD_COZY),
    MOOD("lonely", MOOD_LONELY), MOOD("melancholy", MOOD_LONELY), MOOD("sad", MOOD_LONELY),
    MOOD("energetic", MOOD_ENERGETIC), MOOD("dynamic", MOOD_ENERGETIC), MOOD("action", MOOD_ENERGETIC),
    MOOD("romantic", MOOD_ROMANTIC), MOOD("love", MOOD_ROMANTIC),

    /* ---------------- animation ---------------- */
    AN("spinning", B1U_ANIM_SPIN), AN("rotating", B1U_ANIM_SPIN), AN("spin", B1U_ANIM_SPIN),
    AN("rotate", B1U_ANIM_SPIN), AN("twirling", B1U_ANIM_SPIN), AN("floating", B1U_ANIM_BOB),
    AN("hovering", B1U_ANIM_BOB), AN("levitating", B1U_ANIM_BOB), AN("bobbing", B1U_ANIM_BOB),
    AN("drifting", B1U_ANIM_BOB), AN("pulsing", B1U_ANIM_PULSE), AN("pulsating", B1U_ANIM_PULSE),
    AN("breathing", B1U_ANIM_PULSE), AN("throbbing", B1U_ANIM_PULSE), AN("bouncing", B1U_ANIM_BOUNCE),
    AN("jumping", B1U_ANIM_BOUNCE), AN("swaying", B1U_ANIM_SWAY), AN("waving", B1U_ANIM_SWAY),
    {"dancing", L_ACTION, 4, 0, 0, 0}, {"dances", L_ACTION, 4, 0, 0, 0}, {"dance", L_ACTION, 4, 0, 0, 0},
    {"dancer", L_ACTION, 4, 1, 0, 0}, {"walking", L_ACTION, 2, 0, 0, 0}, {"walks", L_ACTION, 2, 0, 0, 0},
    {"walk", L_ACTION, 2, 0, 0, 0}, {"strolling", L_ACTION, 2, 0, 0, 0}, {"wandering", L_ACTION, 2, 0, 0, 0},
    {"running", L_ACTION, 3, 0, 0, 0}, {"runs", L_ACTION, 3, 0, 0, 0}, {"run", L_ACTION, 3, 0, 0, 0},
    {"jogging", L_ACTION, 3, 0, 0, 0}, {"sprinting", L_ACTION, 3, 0, 0, 0}, {"runner", L_ACTION, 3, 1, 0, 0},
    {"standing-still", L_ACTION, 1, 0, 0, 0}, {"waiting", L_ACTION, 1, 0, 0, 0}, {"meditating", L_ACTION, 1, 0, 0, 0},
    {"idle", L_ACTION, 1, 0, 0, 0}, {"posing", L_ACTION, 1, 0, 0, 0},

    /* ---------------- numbers / size ---------------- */
    NUM("a", 1), NUM("an", 1), NUM("one", 1), NUM("single", 1), NUM("lone", 1), NUM("two", 2), NUM("pair", 2),
    NUM("couple", 2), NUM("twin", 2), NUM("three", 3), NUM("four", 4), NUM("five", 5), NUM("six", 6),
    NUM("seven", 7), NUM("eight", 8), NUM("nine", 9), NUM("ten", 10), NUM("eleven", 11), NUM("twelve", 12),
    NUM("dozen", 12), NUM("few", 3), NUM("several", 5), NUM("some", 4), NUM("many", 9), NUM("lots", 10),
    NUM("dozens", 16), NUM("hundreds", 24), NUM("countless", 24), NUM("numerous", 12),
    SZ("tiny", 0.35f), SZ("small", 0.6f), SZ("little", 0.6f), SZ("mini", 0.5f), SZ("big", 1.6f),
    SZ("large", 1.6f), SZ("huge", 2.4f), SZ("giant", 3.0f), SZ("gigantic", 3.5f), SZ("massive", 3.0f),
    SZ("enormous", 3.2f), SZ("colossal", 4.0f), SZ("tall", 1.5f), SZ("towering", 2.5f),

    /* ---------------- mode / content classes ---------------- */
    {"abstract", L_MOTION, 0, 0, 0, 0}, {"geometric", L_MOTION, 0, 0, 0, 0}, {"motion-graphics", L_MOTION, 0, 0, 0, 0},
    {"motion-design", L_MOTION, 0, 0, 0, 0}, {"music-video", L_MOTION, 0, 0, 0, 0}, {"mv", L_MOTION, 0, 0, 0, 0},
    {"jmv", L_MOTION, 0, 0, 0, 0}, {"typography-free", L_MOTION, 0, 0, 0, 0}, {"shapes", L_MOTION, 0, 0, 0, 0},
    {"minimal", L_MOTION, 0, 0, 0, 0}, {"minimalist", L_MOTION, 0, 0, 0, 0}, {"graphic", L_MOTION, 0, 0, 0, 0},
    {"bauhaus", L_MOTION, 0, 0, 0, 0}, {"pattern", L_MOTION, 0, 0, 0, 0}, {"patterns", L_MOTION, 0, 0, 0, 0},
    {"loop", L_MOTION, 0, 0, 0, 0}, {"visualizer", L_MOTION, 0, 0, 0, 0},
    {"circles", L_FAMILY, 1, 0, 0, 0}, {"dots", L_FAMILY, 1, 0, 0, 0}, {"bars", L_FAMILY, 2, 0, 0, 0},
    {"rectangles", L_FAMILY, 2, 0, 0, 0}, {"squares", L_FAMILY, 2, 0, 0, 0}, {"panels", L_FAMILY, 2, 0, 0, 0},
    {"grids", L_FAMILY, 4, 0, 0, 0}, {"stairs-motif", L_FAMILY, 8, 0, 0, 0}, {"rings", L_FAMILY, 16, 0, 0, 0},
    {"checkerboard", L_FAMILY, 32, 0, 0, 0}, {"lines", L_FAMILY, 64, 0, 0, 0}, {"stripes-motif", L_FAMILY, 64, 0, 0, 0},
    {"fight", L_FIGHT, 0, 0, 0, 0}, {"fighting", L_FIGHT, 0, 0, 0, 0}, {"battle", L_FIGHT, 0, 0, 0, 0},
    {"duel", L_FIGHT, 0, 0, 0, 0}, {"combat", L_FIGHT, 0, 0, 0, 0}, {"sparring", L_FIGHT, 0, 0, 0, 0},
    {"martial-arts", L_FIGHT, 0, 0, 0, 0}, {"kung-fu", L_FIGHT, 0, 0, 0, 0}, {"karate", L_FIGHT, 0, 0, 0, 0},
    {"boxing", L_FIGHT, 0, 0, 0, 0}, {"brawl", L_FIGHT, 0, 0, 0, 0}, {"showdown", L_FIGHT, 0, 0, 0, 0},
    {"fighters", L_FIGHT, 0, 0, 0, 0}, {"fighter", L_PERSON, 0, 0, 0, 0}, {"warrior", L_PERSON, 0, 0, 0, 0},
    {"warriors", L_FIGHT, 0, 0, 0, 0}, {"ninja", L_PERSON, 0, 0, 0, 0}, {"ninjas", L_FIGHT, 0, 0, 0, 0},
    {"samurai", L_PERSON, 0, 0, 0, 0}, {"person", L_PERSON, 0, 0, 0, 0}, {"girl", L_PERSON, 0, 0, 0, 0}, {"boy", L_PERSON, 0, 0, 0, 0},
    {"people", L_PERSON, 0, 0, 0, 0}, {"figure", L_PERSON, 0, 0, 0, 0}, {"athlete", L_PERSON, 0, 0, 0, 0},
    {"traveler", L_PERSON, 0, 0, 0, 0}, {"wanderer", L_PERSON, 0, 0, 0, 0}, {"character", L_PERSON, 0, 0, 0, 0},
    {"characters", L_PERSON, 0, 0, 0, 0}, {"man", L_PERSON, 0, 0, 0, 0}, {"woman", L_PERSON, 0, 0, 0, 0},
    {"hero", L_PERSON, 0, 0, 0, 0}, {"heroes", L_FIGHT, 0, 0, 0, 0}, {"rivals", L_FIGHT, 0, 0, 0, 0},
    {"monk", L_PERSON, 0, 0, 0, 0}, {"boxer", L_PERSON, 0, 0, 0, 0}, {"dojo", L_FIGHT, 1, 0, 0, 0},
    {"arena", L_FIGHT, 1, 0, 0, 0},
    {"fast", L_SPEED, 0, 1.8f, 0, 0}, {"quick", L_SPEED, 0, 1.6f, 0, 0}, {"rapid", L_SPEED, 0, 1.8f, 0, 0},
    {"slow", L_SPEED, 0, 0.5f, 0, 0}, {"slowly", L_SPEED, 0, 0.5f, 0, 0}, {"gentle", L_SPEED, 0, 0.6f, 0, 0},
    {"hyper", L_SPEED, 0, 2.2f, 0, 0}, {"frantic", L_SPEED, 0, 2.2f, 0, 0},
    {"hd", L_QUALITY, 2, 0, 0, 0}, {"4k", L_QUALITY, 2, 0, 0, 0}, {"detailed", L_QUALITY, 2, 0, 0, 0},
    {"high-quality", L_QUALITY, 2, 0, 0, 0}, {"draft", L_QUALITY, 0, 0, 0, 0}, {"preview", L_QUALITY, 0, 0, 0, 0},
    {"corridor", L_PAINT, 1, 0, 0, 0}, {"hallway", L_PAINT, 1, 0, 0, 0}, {"hall", L_PAINT, 1, 0, 0, 0},
    {"school", L_PAINT, 1, 0, 0, 0}, {"classroom", L_PAINT, 1, 0, 0, 0}, {"interior", L_PAINT, 1, 0, 0, 0},
    {"glade", L_PAINT, 0, 0, 0, 0}, {"clearing", L_PAINT, 0, 0, 0, 0}, {"scenery", L_PAINT, 0, 0, 0, 0},
    {"anime-background", L_PAINT, 0, 0, 0, 0}, {"background-art", L_PAINT, 0, 0, 0, 0},
    {"painted-background", L_PAINT, 0, 0, 0, 0}, {"overgrown", L_PAINT, 0, 0, 0, 0},
    {"voice", L_VOICE, 0, 0, 0, 0}, {"singing", L_VOICE, 0, 0, 0, 0}, {"vocals", L_VOICE, 0, 0, 0, 0},
    {"narration", L_VOICE, 0, 0, 0, 0},

    /* ---------------- adjectives treated as flavour (not concepts) ---------------- */
    ADJ("beautiful"), ADJ("stunning"), ADJ("amazing"), ADJ("awesome"), ADJ("cool"), ADJ("nice"), ADJ("pretty"),
    ADJ("detailed-scene"), ADJ("lovely"), ADJ("gorgeous"), ADJ("ancient"), ADJ("old"), ADJ("new"), ADJ("modern"),
    ADJ("futuristic"), ADJ("lush"), ADJ("vast"), ADJ("distant"), ADJ("lonely-place"), ADJ("hidden"), ADJ("secret"),
    ADJ("scene"), ADJ("view"), ADJ("image"), ADJ("picture"), ADJ("video"), ADJ("animation"), ADJ("shot"),
    ADJ("style"), ADJ("styled"), ADJ("quality"), ADJ("ultra"), ADJ("very"), ADJ("super"), ADJ("highly"),
    ADJ("background"), ADJ("foreground"), ADJ("center"), ADJ("middle"), ADJ("sitting"), {"standing", L_ACTION, 1, 0, 0, 0},
    ADJ("made"), ADJ("covered"), ADJ("full"), ADJ("filled"), ADJ("lit"), ADJ("light"), ADJ("lights"),
    ADJ("lighting"), ADJ("cinematography"), ADJ("frame"), ADJ("composition"), ADJ("depth"), ADJ("detail"),
    ADJ("original"), ADJ("japanese"), ADJ("world"), ADJ("place"), ADJ("environment"), ADJ("generate"),
    ADJ("create"), ADJ("make"), ADJ("show"), ADJ("rendering"), ADJ("seconds"), ADJ("second"),
    ADJ("long"), ADJ("short"), ADJ("clip"), ADJ("movie"), ADJ("cinema"), ADJ("look"), ADJ("looking"),
    ADJ("feel"), ADJ("vibe"), ADJ("aesthetic"),

    /* ---------------- stop words ---------------- */
    ST("the"), ST("of"), ST("in"), ST("on"), ST("at"), ST("with"), ST("and"), ST("or"), ST("by"), ST("to"),
    ST("from"), ST("over"), ST("under"), ST("above"), ST("below"), ST("near"), ST("into"), ST("through"),
    ST("across"), ST("behind"), ST("front"), ST("beside"), ST("next"), ST("is"), ST("are"), ST("its"),
    ST("their"), ST("his"), ST("her"), ST("this"), ST("that"), ST("these"), ST("those"), ST("it"), ST("as"),
    ST("for"), ST("while"), ST("during"), ST("like"), ST("against"), ST("between"), ST("among"), ST("inside"),
    ST("outside"), ST("upon"), ST("onto"), ST("toward"), ST("towards"), ST("each"), ST("other"),
    ST("there"), ST("then"), ST("than"), ST("so"), ST("very-"), ST("be"), ST("being"), ST("has"), ST("have"),
    ST("having"), ST("all"), ST("no"), ST("not"), ST("only"), ST("just"), ST("me"), ST("my"), ST("i"),
    ST("we"), ST("our"), ST("you"), ST("your"), ST("please"), ST("can"), ST("could"), ST("would"), ST("should"),
    ST("want"), ST("need"), ST("of-the"), ST("out"), ST("up"), ST("down"), ST("off"), ST("away"), ST("high"),
    ST("low"), ST("deep"), ST("far"), ST("way"), ST("lot"), ST("bit"), ST("kind"), ST("sort"),
};

#define NLEX ((int)(sizeof LEX / sizeof LEX[0]))

const b1u_lex *b1u_lex_find(const char *word) {
    for (int i = 0; i < NLEX; i++)
        if (strcmp(LEX[i].w, word) == 0) return &LEX[i];
    return NULL;
}

int b1u_lex_count(void) { return NLEX; }
const b1u_lex *b1u_lex_at(int i) { return (i >= 0 && i < NLEX) ? &LEX[i] : NULL; }
