#define OPTI_MODEL 0
// GT-16-Rich.
#ifdef VK_MODE
cbuffer Params : register(b0, space0)
#else
cbuffer Params : register(b0)
#endif
{
    // Same layout as baba_neural_sharpen.hlsl / InternalConstantsBaba, so the host can reuse that parameter block
    float Sharpness;    // strength in [0, 2] (the host maps the UI value x2); x StrengthScale() per model (generated)
    float EdgeResponse; // UNUSED by OptiSharpen, kept for the layout
    int Model;          // 0 = Rich, 1 = Crisp
    int ViewMode;       // 0 = normal, 1 = sharpening map (0.5 = unchanged), 2 = change magnitude

    int ClampOutput;
    int DynamicSharpenEnabled;
    int DisplaySizeMV;
    int Debug; // MAS debug tint

    float MotionSharpness; // usually negative
    float MvScaleX;
    float MvScaleY;

    float MotionThreshold;
    float MotionScaleLimit;
    int DisplayWidth;
    int DisplayHeight;

    int MotionWidth;
    int MotionHeight;
    int IsHdr; // UNUSED by OptiSharpen (the maths is the same for SDR and HDR), kept for the layout
};

// OPTI_MODEL: compile with -D OPTI_MODEL=0 (Natural) or 1 (Crisp) for one pipeline per preset (~4-9% faster than
// picking at run time, same output); without it the Model constant picks the preset (one pipeline for both)
#ifdef OPTI_MODEL
#define OPTI_MODEL_SEL OPTI_MODEL
#else
#define OPTI_MODEL_SEL Model
#endif

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
Texture2D<float4> Source : register(t0);

#ifdef VK_MODE
[[vk::binding(2, 0)]]
#endif
Texture2D<float2> Motion : register(t1);

#ifdef VK_MODE
[[vk::binding(3, 0)]]
#endif
RWTexture2D<float4> Dest : register(u0);

// =====================================================================================================
// Rich checkpoint SHA256 fd97b3f30d3174f2b95fd211df7a1dcb38be438877bf66a5ffc12bd4bed981fe
// Crisp (Model 1): runs/Crisp-D10-p50/seed0_best.pt (hc 1.5) (hc adaptive) (hm 16) (low_p 4) (strength x 1.075), seed
// 0, step 10000, val loss 0.06466 Model config: {"slope": 0.2, "eps": 0.0001, "flat_t": 0.01, "ratio_t": 0.05, "luma":
// [0.2125999927520752, 0.7152000069618225, 0.0722000002861023]}; hidden / K: Rich 16 / 0.15, Crisp 12 / 0.15 Windows
// (network input + mean / clamp + flat test): Natural 25 / 13, Crisp 25 / 13 taps (9 = 3x3, 13 = 3x3 + the four at
// distance 2)
// =====================================================================================================

static const float3 kLumaCoeff = float3(0.212599993, 0.715200007, 0.0722000003);
static const float kEps = 9.99999975e-05;  // floor of the mean / luma in the divisions
static const float kFlatT = 0.00999999978; // flat skip where (max - min) / mean < kFlatT
static const float kRatioT = 0.0500000007; // colour: ratio path above kRatioT x the largest channel

static const float kStrengthScale0 = 1.07500005; // GT-16-Rich
static const float kStrengthScale1 = 1.07500005; // Crisp
float StrengthScale() { return (OPTI_MODEL_SEL == 1) ? kStrengthScale1 : kStrengthScale0; }

static const float kLowP0 = 4.0; // Natural: undershoot x (min / max) ** p, 0 = off
static const float kLowP1 = 4.0; // Crisp
float LowP() { return (OPTI_MODEL_SEL == 1) ? kLowP1 : kLowP0; }

static const float kHighContrast0 = 0.0; // Natural: residual / (1 + (range / mean / hc) ** 2), 0 = off
static const float kHighContrast1 = 1.5; // Crisp
float HighContrast() { return (OPTI_MODEL_SEL == 1) ? kHighContrast1 : kHighContrast0; }
static const float kHighContrastAdapt0 = 0.0; // Natural: 1 = hc term x strength / 2 (adaptive), 0 = fixed
static const float kHighContrastAdapt1 = 1.0; // Crisp
float HighContrastAdapt() { return (OPTI_MODEL_SEL == 1) ? kHighContrastAdapt1 : kHighContrastAdapt0; }
static const float kHighContrastMin0 = 16.0; // Natural: residual / (1 + ((mean - min) / min / hm) ** 2), 0 = off
static const float kHighContrastMin1 = 16.0; // Crisp
float HighContrastMin() { return (OPTI_MODEL_SEL == 1) ? kHighContrastMin1 : kHighContrastMin0; }

static const float kGradHead0 = 0.0; // Natural: 1 = G-series gradient-constrained correction, 0 = residual
static const float kGradHead1 = 0.0; // Crisp
float GradHead() { return (OPTI_MODEL_SEL == 1) ? kGradHead1 : kGradHead0; }

bool ClampLowRel() { return true; } // undershoot limited to K x min
static const float kClampK = 0.150000006;
float ClampK() { return kClampK; }

#define OPTI_WIDE 1                    // 1: a model uses the distance-2 taps (20x20 luma tile)
#define OPTI_FULL 1                    // 1: a model uses the full 5x5 window (25 taps)
#define OPTI_DIAG_NONET 0              // 1: TIMING DIAGNOSTIC, network skipped
static const bool kWideMean0 = true;   // Natural: 13-tap network input and mean
static const bool kWideBounds0 = true; // Natural: 13-tap clamp range and flat test
static const bool kWideMean1 = true;   // Crisp
static const bool kWideBounds1 = true;
static const bool kFullMean0 = true;    // Natural: 25-tap network input and mean
static const bool kFullBounds0 = false; // Natural: 25-tap clamp range and flat test
static const bool kFullMean1 = true;    // Crisp
static const bool kFullBounds1 = false;
#define OPTI_SPARSE 0        // 1: sparse far taps (none), generated RunNetSparse
#define OPTI_SPARSE_BORDER 0 // their reach in pixels (tile border)

// GT-16-Rich: 25 -> 16 -> 1. Both learned biases are retained.
static const min16float4 RICH_C[100] = { min16float4(-0.172508836, -0.156117946, 0.142419428, 0.0147388056),
                                         min16float4(0.29001075, 0.0186186805, -0.321799815, 0.202662006),
                                         min16float4(-0.0755952075, 0.153751478, -0.064576976, -0.265316576),
                                         min16float4(-0.238551006, 0.182821423, -0.154521093, -0.174868077),
                                         min16float4(0.0240556691, 0.10131035, 0.201386288, -0.0636307523),
                                         min16float4(0.325833172, 0.0503646992, -0.204767734, -0.21921514),
                                         min16float4(-0.0483376384, -0.287198901, 0.121266782, 0.116070807),
                                         min16float4(-0.0752536282, 0.0553430617, 0.0619062409, -0.000344053959),
                                         min16float4(-0.427764386, -0.289189816, 0.107095815, -0.379810959),
                                         min16float4(0.257135838, -0.0866246149, -0.201239109, -0.0768296272),
                                         min16float4(-0.0139920292, 0.0937216207, 0.000560463173, -0.21859768),
                                         min16float4(-0.402632564, 0.156091928, -0.197042733, 0.273094833),
                                         min16float4(0.0999945328, -0.000396368006, 0.0351293832, 0.0797528103),
                                         min16float4(-0.377810955, 0.175941661, 0.231220633, 0.162319154),
                                         min16float4(-0.492975175, -0.144154638, 0.119087815, 0.143463701),
                                         min16float4(0.402865648, 0.0645108297, 0.230021045, -0.0995468199),
                                         min16float4(0.186484426, 0.222079977, -0.570352018, 0.103645958),
                                         min16float4(0.114919476, 0.283527106, -0.0067855739, -0.340667009),
                                         min16float4(0.160358042, -0.125918165, -0.193156794, 0.178919137),
                                         min16float4(-0.0611893758, -0.255244344, 0.196548581, 0.209131494),
                                         min16float4(-0.23245132, -0.0369164906, 0.112523347, -0.109929152),
                                         min16float4(-0.0413998105, 0.0723062381, -0.112877361, 0.324648798),
                                         min16float4(0.09501791, 0.444128633, -0.291175634, -0.229612067),
                                         min16float4(-0.23612611, 0.0239348486, -0.166781098, 0.119770072),
                                         min16float4(0.104379937, -0.223114014, -0.307505399, 0.283632249),
                                         min16float4(-0.371795416, 0.121326879, -0.20541881, 0.296189487),
                                         min16float4(0.285418719, 0.13553445, 0.14938955, -0.204379663),
                                         min16float4(-0.00609410182, 0.302277446, 0.060886696, 0.191852868),
                                         min16float4(-0.285460323, -0.214878917, -0.226207063, -0.236588553),
                                         min16float4(0.120284237, 0.0900630206, -0.203829303, 0.194503561),
                                         min16float4(0.233700827, 0.363775909, -0.216903031, 0.0420684069),
                                         min16float4(-0.216136917, 0.228942722, -0.224800512, 0.300219119),
                                         min16float4(0.0483398922, -0.194490179, -0.112691604, 0.0647754297),
                                         min16float4(0.000884689041, 0.205162287, -0.072655417, -0.0061808941),
                                         min16float4(-0.0318417102, 0.128289759, -0.120839402, 0.0269133616),
                                         min16float4(-0.034467034, -0.133767456, -0.0762150586, 0.0278336182),
                                         min16float4(-0.103618242, -0.281221271, 0.042371355, -0.165036961),
                                         min16float4(-0.0958402455, 0.063347742, -0.165291071, 0.181659698),
                                         min16float4(0.00178565749, -0.048478689, -0.11049851, 0.164695546),
                                         min16float4(-0.206528917, 0.0901715606, -0.204628006, 0.19592467),
                                         min16float4(-0.0642897561, -0.122178979, 0.114075594, -0.0528222211),
                                         min16float4(0.201958537, -0.103768244, -0.0825739577, -0.0655455664),
                                         min16float4(-0.0103439521, 0.0994050428, 0.138221502, -0.0798570737),
                                         min16float4(-0.0550880022, 0.154004186, -0.266933918, 0.0982317328),
                                         min16float4(-0.236311585, 0.188015819, -0.0725043491, -0.125937194),
                                         min16float4(-0.087038666, -0.0629198477, -0.240029186, -0.0501305498),
                                         min16float4(0.00693922956, -0.150183707, 0.20332931, -0.00717518432),
                                         min16float4(0.0234427713, 0.237379327, -0.196515679, 0.130302072),
                                         min16float4(-0.0418361947, 0.0381299295, 0.0601599924, 0.122541025),
                                         min16float4(0.0577031448, 0.0479468331, -0.126048118, -0.20950678),
                                         min16float4(0.0506374836, -0.0754368082, 0.154469594, -0.0117490022),
                                         min16float4(-0.00188543904, 0.174160346, 0.0801458582, -0.00607593823),
                                         min16float4(-0.0420510173, 0.0343859941, 0.0725558922, -0.0658715069),
                                         min16float4(0.0428262986, 0.210272253, -0.0018241161, 0.0282173641),
                                         min16float4(-0.00755527383, 0.0534062348, 0.114728294, -0.00120835239),
                                         min16float4(0.12218871, 0.142913833, 0.026335882, 0.08622244),
                                         min16float4(-0.0490176864, -0.0134427352, -0.0135973841, 0.0796677172),
                                         min16float4(-0.14636746, 0.216254517, 0.00148494169, 0.079742603),
                                         min16float4(0.0244580507, 0.120429806, -0.122994021, -0.129185677),
                                         min16float4(0.0734870508, -0.00836651307, 0.0450798422, 0.0331423096),
                                         min16float4(0.127061024, -0.0452331454, 0.0618641861, 0.163569689),
                                         min16float4(-0.12449728, 0.039449513, 0.00163165096, 0.0522140749),
                                         min16float4(-0.189571723, 0.147928178, -0.0559735335, 0.0831853524),
                                         min16float4(-0.0522213094, -0.0576939173, 0.0522232652, -0.0675128549),
                                         min16float4(0.0219560303, -0.12037202, 0.0172456019, 0.0533612669),
                                         min16float4(0.0114681255, 0.284430653, -0.0470659174, -0.0653569326),
                                         min16float4(-0.0630114377, 8.78799037e-05, 0.0833310559, 0.0030763871),
                                         min16float4(-0.078956455, 0.167285457, -0.256232649, -0.0784223899),
                                         min16float4(-0.0383021571, -0.0925658718, 0.070079647, 0.187726274),
                                         min16float4(0.0249473453, 0.00260719587, -0.0843102708, -0.137074992),
                                         min16float4(0.0960227251, -0.08116851, 0.197207808, 0.0887139663),
                                         min16float4(0.168761939, 0.10449978, -0.150396913, -0.150169551),
                                         min16float4(-0.0338987485, -0.110658482, 0.0333359092, -0.21382755),
                                         min16float4(-0.0432673059, -0.0871857107, -0.042057585, -0.12304619),
                                         min16float4(-0.164814055, 0.0720540807, 0.116180114, 0.0345076807),
                                         min16float4(0.0171060171, -0.132670298, -0.0418709852, -0.15471752),
                                         min16float4(0.013648116, -0.119521089, -0.169751778, -0.137921646),
                                         min16float4(0.0544949844, -0.14379926, 0.127388671, -0.0885681733),
                                         min16float4(0.0052511571, -0.18043378, 0.0565972477, -0.115910463),
                                         min16float4(-0.0150080426, 0.153748021, -0.134242445, 0.104928568),
                                         min16float4(0.167255312, 0.1539893, -0.0614770055, -0.0135008702),
                                         min16float4(0.039405901, 0.0129610309, -0.129972056, -0.165393725),
                                         min16float4(0.129939511, 0.0571384132, -0.0431779996, 0.0947797),
                                         min16float4(-0.0124067795, 0.0691968203, 0.0733854249, 0.104452506),
                                         min16float4(-0.0512153208, 0.158779308, 0.088917926, -0.0828084052),
                                         min16float4(-0.03339158, -0.0352079645, 0.105047368, 0.0469159782),
                                         min16float4(-0.0154273454, -0.225680649, -0.095137462, -0.19450134),
                                         min16float4(-0.195452183, 0.106027707, -0.181226313, -0.0668590292),
                                         min16float4(0.101276658, -0.0526135787, 0.149768621, -0.139588773),
                                         min16float4(0.105452925, -0.15625079, 0.0515702665, -0.109677456),
                                         min16float4(0.041034013, 0.0330773853, 0.130038932, 0.0619173981),
                                         min16float4(-0.0290283617, -0.0896245986, -0.100929007, -0.0883406252),
                                         min16float4(0.0248038489, 0.0484393016, 0.141888782, -0.0643156767),
                                         min16float4(-0.246933416, -0.265157312, -0.134405106, -0.031606134),
                                         min16float4(-0.163109601, -0.0751182437, 0.0796698257, 0.0259222668),
                                         min16float4(0.202792525, 0.0398549736, -0.1245967, 0.12363942),
                                         min16float4(-0.0502985604, -0.033490818, 0.177895471, -0.104178131),
                                         min16float4(-0.188116223, -0.199513376, 0.141611129, -0.142906964),
                                         min16float4(-0.104736172, -0.0457610264, -0.177940071, 0.0574645251),
                                         min16float4(0.0763384029, -0.11157155, 0.0931713954, 0.159405231) };
static const min16float4 RICH_B[4] = { min16float4(0.113461278, 0.0339595638, -0.118996345, 0.0891073421),
                                       min16float4(0.0591165163, -0.080713436, 0.188858956, 0.109037936),
                                       min16float4(-0.0041450602, 0.104241177, -0.111757644, -0.0185515955),
                                       min16float4(0.133922487, 0.0067122872, -0.106975861, 0.00275489967) };
static const min16float4 RICH_OUT[4] = { min16float4(0.0266775414, 0.0356572121, -0.0833813027, 0.0153032783),
                                         min16float4(-0.040356122, 0.0259394851, 0.0200000051, -0.0244962052),
                                         min16float4(-0.0412439965, -0.0390456654, 0.0424720608, 0.0475710668),
                                         min16float4(0.0285792667, -0.0182801411, 0.0151094999, -0.0214959569) };

float RunNetRich(min16float4 e0, min16float4 e1, min16float4 e2, min16float4 e3, min16float4 e4, min16float4 e5,
                 min16float centre)
{
    min16float4 h0 = RICH_B[0];
    min16float4 h1 = RICH_B[1];
    min16float4 h2 = RICH_B[2];
    min16float4 h3 = RICH_B[3];
    h0 = mad(e0.xxxx, RICH_C[0], h0);
    h1 = mad(e0.xxxx, RICH_C[1], h1);
    h2 = mad(e0.xxxx, RICH_C[2], h2);
    h3 = mad(e0.xxxx, RICH_C[3], h3);
    h0 = mad(e0.yyyy, RICH_C[4], h0);
    h1 = mad(e0.yyyy, RICH_C[5], h1);
    h2 = mad(e0.yyyy, RICH_C[6], h2);
    h3 = mad(e0.yyyy, RICH_C[7], h3);
    h0 = mad(e0.zzzz, RICH_C[8], h0);
    h1 = mad(e0.zzzz, RICH_C[9], h1);
    h2 = mad(e0.zzzz, RICH_C[10], h2);
    h3 = mad(e0.zzzz, RICH_C[11], h3);
    h0 = mad(e0.wwww, RICH_C[12], h0);
    h1 = mad(e0.wwww, RICH_C[13], h1);
    h2 = mad(e0.wwww, RICH_C[14], h2);
    h3 = mad(e0.wwww, RICH_C[15], h3);
    h0 = mad(e1.xxxx, RICH_C[16], h0);
    h1 = mad(e1.xxxx, RICH_C[17], h1);
    h2 = mad(e1.xxxx, RICH_C[18], h2);
    h3 = mad(e1.xxxx, RICH_C[19], h3);
    h0 = mad(e1.yyyy, RICH_C[20], h0);
    h1 = mad(e1.yyyy, RICH_C[21], h1);
    h2 = mad(e1.yyyy, RICH_C[22], h2);
    h3 = mad(e1.yyyy, RICH_C[23], h3);
    h0 = mad(e1.zzzz, RICH_C[24], h0);
    h1 = mad(e1.zzzz, RICH_C[25], h1);
    h2 = mad(e1.zzzz, RICH_C[26], h2);
    h3 = mad(e1.zzzz, RICH_C[27], h3);
    h0 = mad(e1.wwww, RICH_C[28], h0);
    h1 = mad(e1.wwww, RICH_C[29], h1);
    h2 = mad(e1.wwww, RICH_C[30], h2);
    h3 = mad(e1.wwww, RICH_C[31], h3);
    h0 = mad(e2.xxxx, RICH_C[32], h0);
    h1 = mad(e2.xxxx, RICH_C[33], h1);
    h2 = mad(e2.xxxx, RICH_C[34], h2);
    h3 = mad(e2.xxxx, RICH_C[35], h3);
    h0 = mad(e2.yyyy, RICH_C[36], h0);
    h1 = mad(e2.yyyy, RICH_C[37], h1);
    h2 = mad(e2.yyyy, RICH_C[38], h2);
    h3 = mad(e2.yyyy, RICH_C[39], h3);
    h0 = mad(e2.zzzz, RICH_C[40], h0);
    h1 = mad(e2.zzzz, RICH_C[41], h1);
    h2 = mad(e2.zzzz, RICH_C[42], h2);
    h3 = mad(e2.zzzz, RICH_C[43], h3);
    h0 = mad(e2.wwww, RICH_C[44], h0);
    h1 = mad(e2.wwww, RICH_C[45], h1);
    h2 = mad(e2.wwww, RICH_C[46], h2);
    h3 = mad(e2.wwww, RICH_C[47], h3);
    h0 = mad(e3.xxxx, RICH_C[48], h0);
    h1 = mad(e3.xxxx, RICH_C[49], h1);
    h2 = mad(e3.xxxx, RICH_C[50], h2);
    h3 = mad(e3.xxxx, RICH_C[51], h3);
    h0 = mad(e3.yyyy, RICH_C[52], h0);
    h1 = mad(e3.yyyy, RICH_C[53], h1);
    h2 = mad(e3.yyyy, RICH_C[54], h2);
    h3 = mad(e3.yyyy, RICH_C[55], h3);
    h0 = mad(e3.zzzz, RICH_C[56], h0);
    h1 = mad(e3.zzzz, RICH_C[57], h1);
    h2 = mad(e3.zzzz, RICH_C[58], h2);
    h3 = mad(e3.zzzz, RICH_C[59], h3);
    h0 = mad(e3.wwww, RICH_C[60], h0);
    h1 = mad(e3.wwww, RICH_C[61], h1);
    h2 = mad(e3.wwww, RICH_C[62], h2);
    h3 = mad(e3.wwww, RICH_C[63], h3);
    h0 = mad(e4.xxxx, RICH_C[64], h0);
    h1 = mad(e4.xxxx, RICH_C[65], h1);
    h2 = mad(e4.xxxx, RICH_C[66], h2);
    h3 = mad(e4.xxxx, RICH_C[67], h3);
    h0 = mad(e4.yyyy, RICH_C[68], h0);
    h1 = mad(e4.yyyy, RICH_C[69], h1);
    h2 = mad(e4.yyyy, RICH_C[70], h2);
    h3 = mad(e4.yyyy, RICH_C[71], h3);
    h0 = mad(e4.zzzz, RICH_C[72], h0);
    h1 = mad(e4.zzzz, RICH_C[73], h1);
    h2 = mad(e4.zzzz, RICH_C[74], h2);
    h3 = mad(e4.zzzz, RICH_C[75], h3);
    h0 = mad(e4.wwww, RICH_C[76], h0);
    h1 = mad(e4.wwww, RICH_C[77], h1);
    h2 = mad(e4.wwww, RICH_C[78], h2);
    h3 = mad(e4.wwww, RICH_C[79], h3);
    h0 = mad(e5.xxxx, RICH_C[80], h0);
    h1 = mad(e5.xxxx, RICH_C[81], h1);
    h2 = mad(e5.xxxx, RICH_C[82], h2);
    h3 = mad(e5.xxxx, RICH_C[83], h3);
    h0 = mad(e5.yyyy, RICH_C[84], h0);
    h1 = mad(e5.yyyy, RICH_C[85], h1);
    h2 = mad(e5.yyyy, RICH_C[86], h2);
    h3 = mad(e5.yyyy, RICH_C[87], h3);
    h0 = mad(e5.zzzz, RICH_C[88], h0);
    h1 = mad(e5.zzzz, RICH_C[89], h1);
    h2 = mad(e5.zzzz, RICH_C[90], h2);
    h3 = mad(e5.zzzz, RICH_C[91], h3);
    h0 = mad(e5.wwww, RICH_C[92], h0);
    h1 = mad(e5.wwww, RICH_C[93], h1);
    h2 = mad(e5.wwww, RICH_C[94], h2);
    h3 = mad(e5.wwww, RICH_C[95], h3);
    min16float4 ec = (min16float4) centre;
    h0 = mad(ec, RICH_C[96], h0);
    h1 = mad(ec, RICH_C[97], h1);
    h2 = mad(ec, RICH_C[98], h2);
    h3 = mad(ec, RICH_C[99], h3);
    h0 = max(h0, h0 * (min16float) 0.2);
    h1 = max(h1, h1 * (min16float) 0.2);
    h2 = max(h2, h2 * (min16float) 0.2);
    h3 = max(h3, h3 * (min16float) 0.2);

    min16float4 acc = h0 * RICH_OUT[0];
    acc = mad(h1, RICH_OUT[1], acc);
    acc = mad(h2, RICH_OUT[2], acc);
    acc = mad(h3, RICH_OUT[3], acc);
    min16float2 p2 = acc.xy + acc.zw;
    return -0.00308678462 + (float) (p2.x + p2.y);
}

// CRISP: 24 -> 12 -> 12 -> 1, column-major packed weights (biases folded into accumulators)
static const min16float4 CRISP_W3[3] = { min16float4(0.0635122433, 0.1861808, -0.306841552, -0.16264087),
                                         min16float4(-0.835605919, -0.268721789, 0.465061009, -0.242631659),
                                         min16float4(0.170902759, 0.0639438629, 0.213899374, -0.161167473) };
static const min16float4 CRISP_B1[3] = { min16float4(-0.000792280771, 0.000290998403, 0.000121051366, 0.121596716),
                                         min16float4(0.29175806, 0.207075089, 0.00206146482, 0.00186625845),
                                         min16float4(0.0467676893, -0.000382859871, 0.00348980259, 0.00407895306) };
static const min16float4 CRISP_B2[3] = { min16float4(-0.198237121, 0.385649949, -0.146743327, 0.118455902),
                                         min16float4(0.136178434, -0.620382965, -0.0206785779, 0.194727659),
                                         min16float4(-0.0226208121, 0.264337242, 0.0380367413, 0.14329426) };
static const min16float4 CRISP_C1[72] = { min16float4(-0.139410779, -0.282961428, -0.316000402, 0.103208825),
                                          min16float4(-0.0267858766, -0.14126721, -0.156450018, 0.180446759),
                                          min16float4(-0.170443118, 0.750215709, 0.0511711501, 0.160154998),
                                          min16float4(0.550952673, 0.159857616, 0.302365154, 0.420087785),
                                          min16float4(-0.0192212258, -0.569975674, 0.1751488, 0.145050392),
                                          min16float4(-0.442471504, -0.669448018, -0.0223768651, 0.12726517),
                                          min16float4(-0.651213467, 0.308041573, -0.142673299, 0.208482742),
                                          min16float4(-0.235096604, 0.0187003687, 0.195577398, -0.0508956164),
                                          min16float4(-0.0945303515, 0.42174086, 0.0248398129, -0.405955136),
                                          min16float4(-0.0737751871, 0.144356161, 0.619355977, 0.715562701),
                                          min16float4(-0.363970429, -0.132732987, 0.0954412967, 0.0535054468),
                                          min16float4(-0.61957413, -0.636743248, 0.133212954, 0.125688434),
                                          min16float4(0.574411094, -0.59220922, 0.505052686, 0.294498742),
                                          min16float4(0.0565059073, -0.644318342, 0.173119217, 0.148629695),
                                          min16float4(-0.488660753, -0.213054776, 0.0304700825, 0.167895541),
                                          min16float4(0.355522364, 0.0893860459, -0.510825038, -0.129006818),
                                          min16float4(0.121965356, -0.370547563, 0.290274352, -0.266830802),
                                          min16float4(0.112073675, 0.439409047, -0.484317303, 0.0246600062),
                                          min16float4(-0.102208592, -0.349121541, 0.627070427, 0.661921382),
                                          min16float4(-0.174384519, -0.326893687, 0.125392318, 0.0319996774),
                                          min16float4(-0.740828216, -0.285249025, 0.603928149, 0.156303108),
                                          min16float4(-0.132362202, 0.717636526, -0.483207613, 0.144716635),
                                          min16float4(-0.0991982892, -0.156293839, -0.173813418, 0.144372374),
                                          min16float4(0.0358758681, 0.1195416, -0.240048066, 0.118030049),
                                          min16float4(-0.32972002, -0.303072304, 0.0209265836, 0.00596784335),
                                          min16float4(-0.177422941, -0.0209658314, -0.226853997, -0.0234308876),
                                          min16float4(0.117907569, 0.364348948, 0.0829016045, -0.226138785),
                                          min16float4(0.217657626, -0.149191305, -0.475039393, 0.0102296891),
                                          min16float4(-0.0286648795, -0.135920882, -0.178475022, -0.130251482),
                                          min16float4(0.0646013096, 0.222278938, 0.298027277, 0.086030297),
                                          min16float4(-0.36591953, 0.354520768, -0.186924234, 0.175904021),
                                          min16float4(-0.266727418, 0.104457326, -0.229651868, 0.0284338389),
                                          min16float4(0.0725988746, -0.0160877351, 0.127457708, -0.22042194),
                                          min16float4(0.1535687, 0.125762567, -0.420140684, 0.0525903702),
                                          min16float4(-0.186702758, 0.0877323225, -0.198028073, -0.167104512),
                                          min16float4(0.108291239, 0.0325189792, -0.058163844, -0.0068024369),
                                          min16float4(0.0234478954, -0.163541645, -0.0573194884, 0.0251575056),
                                          min16float4(0.0544046946, -0.0462519787, 0.0518137179, 0.0369108804),
                                          min16float4(-0.0964385048, 0.159446687, 0.161524758, 0.0479174294),
                                          min16float4(0.0952694118, 0.31893006, 0.00735084806, -0.158255443),
                                          min16float4(-0.0441780649, 0.0989649594, -0.195506379, 0.0603284501),
                                          min16float4(0.100721046, -0.393285841, -0.0870452374, -0.0986523926),
                                          min16float4(0.352227569, 0.0297727045, -0.0936409384, -0.203314289),
                                          min16float4(0.0354533568, 0.119038202, 0.108437061, -0.0450445861),
                                          min16float4(-0.00412153965, -0.230230987, -0.0450007319, -0.134685844),
                                          min16float4(-0.184352577, 0.032857731, 0.0883349553, 0.0501601249),
                                          min16float4(0.00687882304, -0.0819417462, 0.0886197612, -0.0678282008),
                                          min16float4(0.00283843884, 0.0682479143, 0.0443993844, 0.0637731329),
                                          min16float4(-0.0823496953, 0.192527056, 0.285915017, -0.230823427),
                                          min16float4(-0.063794665, 0.0772587135, -0.198609993, -0.0877911597),
                                          min16float4(0.187974229, -0.291309029, -0.338125378, 0.0225052778),
                                          min16float4(0.376508176, -0.203381464, -0.00407624338, -0.302017629),
                                          min16float4(0.0740694329, 0.033364892, 0.0813387483, -0.0607177578),
                                          min16float4(0.0545991324, -0.100780979, -0.0969134867, -0.127950996),
                                          min16float4(-0.321239114, 0.0237472542, 0.367036521, -0.131719828),
                                          min16float4(-0.109421983, 0.177121714, 0.0491099171, -0.223852485),
                                          min16float4(0.0402623266, -0.134043247, -0.0530096032, -0.138392046),
                                          min16float4(0.114930131, -0.408567846, 0.183146402, -0.228935808),
                                          min16float4(-0.0184798092, 0.121201344, -0.197221622, 0.0230025593),
                                          min16float4(0.030575376, 0.0374447182, -0.0628733188, -0.0563758016),
                                          min16float4(0.181832701, -0.0185053051, -0.173549101, 0.000635466655),
                                          min16float4(0.0560103208, -0.0546578467, 0.0536387041, 0.0675515383),
                                          min16float4(-0.0447211042, 0.0282110535, 0.0645244494, -0.0345254987),
                                          min16float4(-0.252397865, 0.000157907343, 0.323131144, -0.165393963),
                                          min16float4(-0.0343415849, 0.0625471622, 0.110804573, -0.204022646),
                                          min16float4(0.050387729, -0.111041553, 0.0484543145, -0.11602053),
                                          min16float4(-0.029002443, -0.312894166, 0.31150803, -0.214492306),
                                          min16float4(-0.0136220595, 0.0467882231, -0.168263927, -0.0818011314),
                                          min16float4(0.0821402743, 0.0187871736, -0.116008282, 0.0938837677),
                                          min16float4(-0.00489762798, 0.186845854, -0.114502646, 0.0166712739),
                                          min16float4(0.0595340766, -0.0867050514, 0.0414180532, 0.0387205593),
                                          min16float4(-0.0382136703, -0.044971291, 0.125198364, 0.0193772409) };
static const min16float4 CRISP_C2[36] = { min16float4(-0.208592579, 0.26814878, 0.318483531, -0.284136742),
                                          min16float4(-0.729938388, -0.327809453, -1.30642128, 0.102026001),
                                          min16float4(-0.417426735, 0.0457045324, 0.459175229, 0.295437604),
                                          min16float4(0.321285993, 0.0325476341, 0.242509931, -0.309119999),
                                          min16float4(-0.689926744, -0.320211232, -1.01641583, 0.16496022),
                                          min16float4(-0.495602518, 0.110714927, 0.28877455, 0.0416086279),
                                          min16float4(0.328309119, 0.254795223, 0.348087519, -0.220572248),
                                          min16float4(-0.779114068, -0.473790944, -1.35294378, 0.151252046),
                                          min16float4(-0.418747574, -0.205742791, 0.326171994, -0.0802007169),
                                          min16float4(-0.221968174, 0.374833286, 0.197357506, 0.160884351),
                                          min16float4(0.00854920968, -0.41055429, -0.381525815, 0.105053224),
                                          min16float4(0.0738779232, 0.145847067, 0.302675843, -0.00126134895),
                                          min16float4(0.0400227755, -0.001416474, 0.183986112, -0.240198985),
                                          min16float4(-0.103910081, 0.211841136, 0.268040329, -0.140127987),
                                          min16float4(0.308090955, 0.267123342, 0.126722917, 0.152433991),
                                          min16float4(0.0733222067, -0.0189183652, 0.146573111, -0.298595548),
                                          min16float4(-0.379427195, 0.333762527, 0.0322214179, -0.186833888),
                                          min16float4(-0.15300478, -0.0849047676, -0.421952575, -0.512349665),
                                          min16float4(-0.179461807, 0.126966268, -0.0789324567, 0.319117546),
                                          min16float4(0.174177125, 0.228110373, 0.304789811, -0.161719441),
                                          min16float4(0.0864521787, -0.10065385, -0.283612818, -0.0501886979),
                                          min16float4(-0.0962739512, 0.0817268118, -0.0544725545, 0.309945941),
                                          min16float4(0.119390197, 0.0478462242, 0.198726669, -0.140210152),
                                          min16float4(0.118376546, -0.0236869752, -0.231762886, -0.026110366),
                                          min16float4(0.214233354, 0.0709877163, 0.350293189, -0.327704787),
                                          min16float4(-0.399713159, -0.0496523343, -0.0609619096, -0.302439481),
                                          min16float4(-0.111920215, -0.0298736468, -0.363487661, -0.473412067),
                                          min16float4(-0.0447640903, 0.230031788, 0.323749095, -0.268048435),
                                          min16float4(-0.832640052, -0.40588823, -1.20231104, 0.225515187),
                                          min16float4(-0.565498471, 0.0543033555, 0.392138749, 0.108625486),
                                          min16float4(-0.251562327, -0.137908623, 0.0902452767, 0.0543258563),
                                          min16float4(-0.406206906, 0.0259226877, -0.423677295, -0.254793048),
                                          min16float4(-0.175730795, 0.116495579, -0.108212084, -0.0854657441),
                                          min16float4(-0.18859151, 0.0712533742, -0.0843664855, 0.250151753),
                                          min16float4(0.111405313, 0.358594656, 0.236958981, -0.137794286),
                                          min16float4(0.117831998, 0.131904215, -0.273750275, 0.020954797) };
static const float CRISP_R0 = 0.100837752; // network output for a flat input, subtracted

float RunNetCrisp(min16float4 e0, min16float4 e1, min16float4 e2, min16float4 e3, min16float4 e4, min16float4 e5)
{
    min16float4 h0 = CRISP_B1[0];
    min16float4 h1 = CRISP_B1[1];
    min16float4 h2 = CRISP_B1[2];
    h0 = mad(e0.xxxx, CRISP_C1[0], h0);
    h1 = mad(e0.xxxx, CRISP_C1[1], h1);
    h2 = mad(e0.xxxx, CRISP_C1[2], h2);
    h0 = mad(e0.yyyy, CRISP_C1[3], h0);
    h1 = mad(e0.yyyy, CRISP_C1[4], h1);
    h2 = mad(e0.yyyy, CRISP_C1[5], h2);
    h0 = mad(e0.zzzz, CRISP_C1[6], h0);
    h1 = mad(e0.zzzz, CRISP_C1[7], h1);
    h2 = mad(e0.zzzz, CRISP_C1[8], h2);
    h0 = mad(e0.wwww, CRISP_C1[9], h0);
    h1 = mad(e0.wwww, CRISP_C1[10], h1);
    h2 = mad(e0.wwww, CRISP_C1[11], h2);
    h0 = mad(e1.xxxx, CRISP_C1[12], h0);
    h1 = mad(e1.xxxx, CRISP_C1[13], h1);
    h2 = mad(e1.xxxx, CRISP_C1[14], h2);
    h0 = mad(e1.yyyy, CRISP_C1[15], h0);
    h1 = mad(e1.yyyy, CRISP_C1[16], h1);
    h2 = mad(e1.yyyy, CRISP_C1[17], h2);
    h0 = mad(e1.zzzz, CRISP_C1[18], h0);
    h1 = mad(e1.zzzz, CRISP_C1[19], h1);
    h2 = mad(e1.zzzz, CRISP_C1[20], h2);
    h0 = mad(e1.wwww, CRISP_C1[21], h0);
    h1 = mad(e1.wwww, CRISP_C1[22], h1);
    h2 = mad(e1.wwww, CRISP_C1[23], h2);
    h0 = mad(e2.xxxx, CRISP_C1[24], h0);
    h1 = mad(e2.xxxx, CRISP_C1[25], h1);
    h2 = mad(e2.xxxx, CRISP_C1[26], h2);
    h0 = mad(e2.yyyy, CRISP_C1[27], h0);
    h1 = mad(e2.yyyy, CRISP_C1[28], h1);
    h2 = mad(e2.yyyy, CRISP_C1[29], h2);
    h0 = mad(e2.zzzz, CRISP_C1[30], h0);
    h1 = mad(e2.zzzz, CRISP_C1[31], h1);
    h2 = mad(e2.zzzz, CRISP_C1[32], h2);
    h0 = mad(e2.wwww, CRISP_C1[33], h0);
    h1 = mad(e2.wwww, CRISP_C1[34], h1);
    h2 = mad(e2.wwww, CRISP_C1[35], h2);
    h0 = mad(e3.xxxx, CRISP_C1[36], h0);
    h1 = mad(e3.xxxx, CRISP_C1[37], h1);
    h2 = mad(e3.xxxx, CRISP_C1[38], h2);
    h0 = mad(e3.yyyy, CRISP_C1[39], h0);
    h1 = mad(e3.yyyy, CRISP_C1[40], h1);
    h2 = mad(e3.yyyy, CRISP_C1[41], h2);
    h0 = mad(e3.zzzz, CRISP_C1[42], h0);
    h1 = mad(e3.zzzz, CRISP_C1[43], h1);
    h2 = mad(e3.zzzz, CRISP_C1[44], h2);
    h0 = mad(e3.wwww, CRISP_C1[45], h0);
    h1 = mad(e3.wwww, CRISP_C1[46], h1);
    h2 = mad(e3.wwww, CRISP_C1[47], h2);
    h0 = mad(e4.xxxx, CRISP_C1[48], h0);
    h1 = mad(e4.xxxx, CRISP_C1[49], h1);
    h2 = mad(e4.xxxx, CRISP_C1[50], h2);
    h0 = mad(e4.yyyy, CRISP_C1[51], h0);
    h1 = mad(e4.yyyy, CRISP_C1[52], h1);
    h2 = mad(e4.yyyy, CRISP_C1[53], h2);
    h0 = mad(e4.zzzz, CRISP_C1[54], h0);
    h1 = mad(e4.zzzz, CRISP_C1[55], h1);
    h2 = mad(e4.zzzz, CRISP_C1[56], h2);
    h0 = mad(e4.wwww, CRISP_C1[57], h0);
    h1 = mad(e4.wwww, CRISP_C1[58], h1);
    h2 = mad(e4.wwww, CRISP_C1[59], h2);
    h0 = mad(e5.xxxx, CRISP_C1[60], h0);
    h1 = mad(e5.xxxx, CRISP_C1[61], h1);
    h2 = mad(e5.xxxx, CRISP_C1[62], h2);
    h0 = mad(e5.yyyy, CRISP_C1[63], h0);
    h1 = mad(e5.yyyy, CRISP_C1[64], h1);
    h2 = mad(e5.yyyy, CRISP_C1[65], h2);
    h0 = mad(e5.zzzz, CRISP_C1[66], h0);
    h1 = mad(e5.zzzz, CRISP_C1[67], h1);
    h2 = mad(e5.zzzz, CRISP_C1[68], h2);
    h0 = mad(e5.wwww, CRISP_C1[69], h0);
    h1 = mad(e5.wwww, CRISP_C1[70], h1);
    h2 = mad(e5.wwww, CRISP_C1[71], h2);
    h0 = max(h0, h0 * (min16float) 0.200000003); // LeakyReLU
    h1 = max(h1, h1 * (min16float) 0.200000003);
    h2 = max(h2, h2 * (min16float) 0.200000003);

    min16float4 g0 = CRISP_B2[0];
    min16float4 g1 = CRISP_B2[1];
    min16float4 g2 = CRISP_B2[2];
    g0 = mad(h0.xxxx, CRISP_C2[0], g0);
    g1 = mad(h0.xxxx, CRISP_C2[1], g1);
    g2 = mad(h0.xxxx, CRISP_C2[2], g2);
    g0 = mad(h0.yyyy, CRISP_C2[3], g0);
    g1 = mad(h0.yyyy, CRISP_C2[4], g1);
    g2 = mad(h0.yyyy, CRISP_C2[5], g2);
    g0 = mad(h0.zzzz, CRISP_C2[6], g0);
    g1 = mad(h0.zzzz, CRISP_C2[7], g1);
    g2 = mad(h0.zzzz, CRISP_C2[8], g2);
    g0 = mad(h0.wwww, CRISP_C2[9], g0);
    g1 = mad(h0.wwww, CRISP_C2[10], g1);
    g2 = mad(h0.wwww, CRISP_C2[11], g2);
    g0 = mad(h1.xxxx, CRISP_C2[12], g0);
    g1 = mad(h1.xxxx, CRISP_C2[13], g1);
    g2 = mad(h1.xxxx, CRISP_C2[14], g2);
    g0 = mad(h1.yyyy, CRISP_C2[15], g0);
    g1 = mad(h1.yyyy, CRISP_C2[16], g1);
    g2 = mad(h1.yyyy, CRISP_C2[17], g2);
    g0 = mad(h1.zzzz, CRISP_C2[18], g0);
    g1 = mad(h1.zzzz, CRISP_C2[19], g1);
    g2 = mad(h1.zzzz, CRISP_C2[20], g2);
    g0 = mad(h1.wwww, CRISP_C2[21], g0);
    g1 = mad(h1.wwww, CRISP_C2[22], g1);
    g2 = mad(h1.wwww, CRISP_C2[23], g2);
    g0 = mad(h2.xxxx, CRISP_C2[24], g0);
    g1 = mad(h2.xxxx, CRISP_C2[25], g1);
    g2 = mad(h2.xxxx, CRISP_C2[26], g2);
    g0 = mad(h2.yyyy, CRISP_C2[27], g0);
    g1 = mad(h2.yyyy, CRISP_C2[28], g1);
    g2 = mad(h2.yyyy, CRISP_C2[29], g2);
    g0 = mad(h2.zzzz, CRISP_C2[30], g0);
    g1 = mad(h2.zzzz, CRISP_C2[31], g1);
    g2 = mad(h2.zzzz, CRISP_C2[32], g2);
    g0 = mad(h2.wwww, CRISP_C2[33], g0);
    g1 = mad(h2.wwww, CRISP_C2[34], g1);
    g2 = mad(h2.wwww, CRISP_C2[35], g2);
    g0 = max(g0, g0 * (min16float) 0.200000003);
    g1 = max(g1, g1 * (min16float) 0.200000003);
    g2 = max(g2, g2 * (min16float) 0.200000003);

    min16float4 acc = g0 * CRISP_W3[0];
    acc = mad(g1, CRISP_W3[1], acc);
    acc = mad(g2, CRISP_W3[2], acc);
    min16float2 p2 = acc.xy + acc.zw;
    return (float) (p2.x + p2.y) - CRISP_R0;
}

// d0 = taps 0-3, d1 = taps 5-8, d2 = taps 9-12 (up, left, right, down at distance 2), d3-d5 = taps 13-24 (the rest of
// the 5x5, row major) (minus the centre, divided by the model's mean)
float RunNet(min16float4 d0, min16float4 d1, min16float4 d2, min16float4 d3, min16float4 d4, min16float4 d5,
             min16float centre)
{
    float r;

    [branch] if (OPTI_MODEL_SEL == 1) r = RunNetCrisp(d0, d1, d2, d3, d4, d5);
    else r = RunNetRich(d0, d1, d2, d3, d4, d5, centre);

    return r;
}
// =================================== end of generated code ====================================

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

#if OPTI_SPARSE_BORDER > 2
// sparse far taps (generated RunNetSparse): border = their reach
#define TILE (16 + 2 * OPTI_SPARSE_BORDER)
#elif OPTI_WIDE
// 16x16 thread group + 2-pixel border on each side for the 3x3 and the distance-2 luma taps
#define TILE 20
#else
// 16x16 thread group + 1-pixel border on each side for the 3x3 luma taps
#define TILE 18
#endif
#define BORDER ((TILE - 16) / 2)
// Pad row stride to 16 (mod 32) so 16-wide rows in a 32-lane wave hit distinct LDS banks (1-way Wave32, 2-way Wave64)
#define TILE_STRIDE ((((TILE) + 15) / 32) * 32 + 16)
groupshared float s_luma[TILE][TILE_STRIDE];

float GetLuma(float3 rgb) { return dot(rgb, kLumaCoeff); }

// Bit test, fxc can optimize isfinite / isnan away
bool IsFinite(float x) { return (asuint(x) & 0x7f800000) != 0x7f800000; }

// Tile luma, prepared once per texel: negative luma (wide gamut / scRGB) clamps to 0, non-finite stores +Inf.
// Because every valid entry is >= 0, +Inf propagates strictly through sums and max so one IsFinite() check replaces 25
// tap tests.
float TileLuma(float3 rgb)
{
    float l = GetLuma(rgb);
    return IsFinite(l) ? max(l, 0.0) : asfloat(0x7f800000);
}

int2 ClampCoord(int2 p) { return int2(clamp(p.x, 0, DisplayWidth - 1), clamp(p.y, 0, DisplayHeight - 1)); }

int2 ClampMotionCoord(int2 p) { return int2(clamp(p.x, 0, MotionWidth - 1), clamp(p.y, 0, MotionHeight - 1)); }

float3 LoadColor(int2 p) { return Source.Load(int3(ClampCoord(p), 0)).rgb; }

float2 LoadMotion(int2 p) { return Motion.Load(int3(ClampMotionCoord(p), 0)).rg; }

// Same motion adaptive logic as the depth aware and Baba shaders, result is the final strength in [0, 2]
float ComputeAdaptiveSharpness(int2 pixelCoord)
{
    float setSharpness = Sharpness;

    if (DynamicSharpenEnabled > 0)
    {
        float2 mv;

        if (DisplaySizeMV > 0)
        {
            mv = LoadMotion(pixelCoord);
        }
        else
        {
            float2 mvf =
                (float2(pixelCoord) + 0.5) * (float2(MotionWidth, MotionHeight) / float2(DisplayWidth, DisplayHeight));
            mv = LoadMotion(int2(mvf));
        }

        float motion = max(abs(mv.x * MvScaleX), abs(mv.y * MvScaleY));
        float denom = max(MotionScaleLimit - MotionThreshold, 1e-6);
        setSharpness += saturate((motion - MotionThreshold) / denom) * MotionSharpness;
    }

    return clamp(setSharpness, 0.0, 2.0);
}

// Reddish for sharpness added by motion, greenish for removed
float3 ApplyMasDebugTint(float3 color, float baseSharpness, float adaptiveSharpness)
{
    float motionBoost = max(adaptiveSharpness - baseSharpness, 0.0);
    float motionReduce = max(baseSharpness - adaptiveSharpness, 0.0);

    color.x *= 1.0 + 12.0 * motionBoost;
    color.y *= 1.0 + 12.0 * motionReduce;

    return color;
}

void WritePassthrough(int2 p, float3 c, float alpha, float intensity)
{
    if (Debug > 0 && DynamicSharpenEnabled > 0)
        c = ApplyMasDebugTint(c, Sharpness, intensity);

    if (ClampOutput > 0)
        c = saturate(c);

    Dest[p] = float4(c, alpha);
}

// Avoids Motion.Load on flat and non-finite pixels when MAS debug tint is disabled
void WritePassthroughDeferred(int2 p, float3 c, float alpha)
{
    if (Debug > 0 && DynamicSharpenEnabled > 0)
        c = ApplyMasDebugTint(c, Sharpness, ComputeAdaptiveSharpness(p));

    if (ClampOutput > 0)
        c = saturate(c);

    Dest[p] = float4(c, alpha);
}

// no sparse far taps

// -----------------------------------------------------------------------------
// Main
// -----------------------------------------------------------------------------

[numthreads(16, 16, 1)] void CSMain(uint3 DTid : SV_DispatchThreadID, uint3 GTid : SV_GroupThreadID,
                                    uint3 Gid : SV_GroupID, uint GIndex : SV_GroupIndex)
{
    const int2 p = int2(DTid.x, DTid.y);

    // Dispatch-uniform passthrough when sharpening and MAS are off (barrier-safe)
    if (Sharpness <= 0.0 && DynamicSharpenEnabled <= 0 && ViewMode == 0)
    {
        if (p.x < DisplayWidth && p.y < DisplayHeight)
        {
            float4 src = Source.Load(int3(p, 0));
            float3 outC = (ClampOutput > 0) ? saturate(src.rgb) : src.rgb;
            Dest[p] = float4(outC, src.a);
        }
        return;
    }

    const int2 groupOrigin = int2(Gid.xy) * 16 - BORDER;

    // Luma tile of the group, borders are clamped (replicated).
    // For 18x18 / 20x20 tiles, each thread loads its own interior pixel (eliminating the post-barrier center reload:
    // 656 -> 400 loads/group for 20x20) while threads 0..borderCount-1 issue one border load concurrently.
#if TILE == 20
    const float4 source = Source.Load(int3(ClampCoord(p), 0));

    if (GIndex < 144)
    {
        int2 bLocal;
        if (GIndex < 80)
        {
            uint r = GIndex / 20;
            bLocal = int2((int) (GIndex - r * 20), (int) ((r < 2) ? r : (r + 16)));
        }
        else
        {
            uint k = GIndex - 80;
            bLocal = int2((int) ((k & 1) + (((k & 32) != 0) ? 18 : 0)), (int) (2 + ((k >> 1) & 15)));
        }

        const float3 bc = LoadColor(groupOrigin + bLocal);
        s_luma[bLocal.y][bLocal.x] = TileLuma(bc);
    }

    s_luma[GTid.y + BORDER][GTid.x + BORDER] = TileLuma(source.rgb);
#elif TILE == 18
    const float4 source = Source.Load(int3(ClampCoord(p), 0));

    if (GIndex < 68)
    {
        int2 bLocal;
        if (GIndex < 36)
        {
            uint r = GIndex / 18;
            bLocal = int2((int) (GIndex - r * 18), (int) (r * 17));
        }
        else
        {
            uint k = GIndex - 36;
            bLocal = int2((int) ((k & 1) * 17), (int) (1 + (k >> 1)));
        }

        const float3 bc = LoadColor(groupOrigin + bLocal);
        s_luma[bLocal.y][bLocal.x] = TileLuma(bc);
    }

    s_luma[GTid.y + BORDER][GTid.x + BORDER] = TileLuma(source.rgb);
#else
    for (uint tp = GIndex; tp < TILE * TILE / 2; tp += 256)
    {
        const uint t2 = tp * 2;
        const int2 local = int2(t2 % TILE, t2 / TILE);
        const int2 q = groupOrigin + local;
        const float3 c0 = LoadColor(q);
        const float3 c1 = LoadColor(q + int2(1, 0));
        s_luma[local.y][local.x] = TileLuma(c0);
        s_luma[local.y][local.x + 1] = TileLuma(c1);
    }
#endif

    GroupMemoryBarrierWithGroupSync();

    // Guard against oversized dispatch
    if (p.x >= DisplayWidth || p.y >= DisplayHeight)
        return;

#if TILE != 20 && TILE != 18
    const float4 source = Source.Load(int3(p, 0));
#endif
    const float3 c = source.rgb;

    // Luma of the 3x3 neighbourhood from shared memory, row major (0 1 2 / 3 4 5 / 6 7 8)
    const int2 s = int2(GTid.xy) + BORDER;
    float4 t0 = float4(s_luma[s.y - 1][s.x - 1], s_luma[s.y - 1][s.x], s_luma[s.y - 1][s.x + 1], s_luma[s.y][s.x - 1]);
    float lumaC = s_luma[s.y][s.x];
    float4 t1 = float4(s_luma[s.y][s.x + 1], s_luma[s.y + 1][s.x - 1], s_luma[s.y + 1][s.x], s_luma[s.y + 1][s.x + 1]);

    // Balanced 3x3 min / max / sum
    float4 lo3 = min(t0, t1);
    float4 hi3 = max(t0, t1);
    float4 sum4 = t0 + t1;
    float mn = min(lumaC, min(min(lo3.x, lo3.y), min(lo3.z, lo3.w)));
    float mx = max(lumaC, max(max(hi3.x, hi3.y), max(hi3.z, hi3.w)));
    float sum = lumaC + (sum4.x + sum4.y) + (sum4.z + sum4.w);
    float mean = sum * (1.0 / 9.0);
    float finiteCheck = sum;

#if OPTI_WIDE
    // Distance-2 taps in training order: up, left, right, down (models with 13 or 25 taps)
    const bool wideMean = (OPTI_MODEL_SEL == 1) ? kWideMean1 : kWideMean0;
    const bool wideBounds = (OPTI_MODEL_SEL == 1) ? kWideBounds1 : kWideBounds0;
    float4 tapsW = float4(s_luma[s.y - 2][s.x], s_luma[s.y][s.x - 2], s_luma[s.y][s.x + 2], s_luma[s.y + 2][s.x]);

    if (wideBounds)
    {
        mn = min(mn, min(min(tapsW.x, tapsW.y), min(tapsW.z, tapsW.w)));
        mx = max(mx, max(max(tapsW.x, tapsW.y), max(tapsW.z, tapsW.w)));
        finiteCheck = max(finiteCheck, mx);
    }

    float sumW = 0.0;
    if (wideMean)
    {
        sumW = (tapsW.x + tapsW.y) + (tapsW.z + tapsW.w);
        mean = (sum + sumW) * (1.0 / 13.0);
        finiteCheck = max(finiteCheck, sum + sumW);
    }
#endif

#if OPTI_FULL
    // The rest of the 5x5 (25-tap models), row major: D0 = row -2, D1 = the outer pixels of rows -1 / +1, D2 = row +2
    const bool fullMean = (OPTI_MODEL_SEL == 1) ? kFullMean1 : kFullMean0;
    const bool fullBounds = (OPTI_MODEL_SEL == 1) ? kFullBounds1 : kFullBounds0;
    float4 tapsD0 =
        float4(s_luma[s.y - 2][s.x - 2], s_luma[s.y - 2][s.x - 1], s_luma[s.y - 2][s.x + 1], s_luma[s.y - 2][s.x + 2]);
    float4 tapsD1 =
        float4(s_luma[s.y - 1][s.x - 2], s_luma[s.y - 1][s.x + 2], s_luma[s.y + 1][s.x - 2], s_luma[s.y + 1][s.x + 2]);
    float4 tapsD2 =
        float4(s_luma[s.y + 2][s.x - 2], s_luma[s.y + 2][s.x - 1], s_luma[s.y + 2][s.x + 1], s_luma[s.y + 2][s.x + 2]);

    if (fullBounds)
    {
        float4 lo4 = min(min(tapsD0, tapsD1), tapsD2);
        float4 hi4 = max(max(tapsD0, tapsD1), tapsD2);
        mn = min(mn, min(min(lo4.x, lo4.y), min(lo4.z, lo4.w)));
        mx = max(mx, max(max(hi4.x, hi4.y), max(hi4.z, hi4.w)));
        finiteCheck = max(finiteCheck, mx);
    }

    if (fullMean)
    {
        if (!wideMean)
            sumW = (tapsW.x + tapsW.y) + (tapsW.z + tapsW.w);
        float4 sumD4 = tapsD0 + tapsD1 + tapsD2;
        float sum25 = (sum + sumW) + ((sumD4.x + sumD4.y) + (sumD4.z + sumD4.w));
        mean = sum25 * (1.0 / 25.0);
        finiteCheck = sum25;
    }
#endif

    // An Inf / NaN would poison the whole neighbourhood, leave the pixel as it is
    if (!IsFinite(finiteCheck))
    {
        WritePassthroughDeferred(p, c, source.a);
        return;
    }

    // Negative luma (wide gamut / scRGB) was clamped to 0 at the tile load (TileLuma)
    float meanClamped = max(mean, kEps);
    float range = mx - mn;

    // Flat skip: keeps flat areas bit exact and skips both the inv division and Motion.Load
    bool flat = range < kFlatT * meanClamped;

    [branch] if (flat && ViewMode == 0)
    {
        WritePassthroughDeferred(p, c, source.a);
        return;
    }

    float intensity = ComputeAdaptiveSharpness(p);

    // Nothing to add, the debug views still need the network so they skip this
    if (intensity <= 0.0 && ViewMode == 0)
    {
        WritePassthrough(p, c, source.a, intensity);
        return;
    }

    float inv = 1.0 / meanClamped;
    float negCInv = -lumaC * inv;
    float4 inv4 = (float4) inv;
    float4 negCInv4 = (float4) negCInv;

    // Scale free features: neighbour minus centre, in units of the local mean (fused mad)
    min16float4 d0 = (min16float4) mad(t0, inv4, negCInv4);
    min16float4 d1 = (min16float4) mad(t1, inv4, negCInv4);

#if OPTI_FULL
    min16float4 d2 = (min16float4) mad(tapsW, inv4, negCInv4);
    min16float4 d3 = (min16float4) mad(tapsD0, inv4, negCInv4);
    min16float4 d4 = (min16float4) mad(tapsD1, inv4, negCInv4);
    min16float4 d5 = (min16float4) mad(tapsD2, inv4, negCInv4);
#if OPTI_DIAG_NONET // timing diagnostic only: everything but the network (features still used, so they are kept)
    float r = 1e-30 * dot((float4) (d0 + d1 + d2 + d3 + d4 + d5), 1.0);
#elif OPTI_SPARSE
    float r = RunNetSparse(d0, d1, d2, d3, d4, d5, s, p, groupOrigin, lumaC, inv);
#else
    float r = RunNet(d0, d1, d2, d3, d4, d5, (min16float) (-negCInv - 1.0));
#endif
#elif OPTI_WIDE
    min16float4 d2 = (min16float4) mad(tapsW, inv4, negCInv4);
#if OPTI_DIAG_NONET
    float r = 1e-30 * dot((float4) (d0 + d1 + d2), 1.0);
#else
    float r = RunNet(d0, d1, d2);
#endif
#else
#if OPTI_DIAG_NONET
    float r = 1e-30 * dot((float4) (d0 + d1), 1.0);
#else
    float r = RunNet(d0, d1);
#endif
#endif
    // GradHead() > 0 (G-series, user 2026-12-09): r is the scalar of a gradient-constrained luma correction,
    // dL = tanh(r) * 0.5 * (|gx| + |gy|) * v / 0.4, gx / gy = central differences of the 3x3 taps, v = the slider curve
    // (host slider u = intensity / 2: 0 -> 0, 0.4 -> 0.7, 1.0 -> 1.2, piecewise linear; strength scale 1); the limiter
    // factors then act on dL and lumaOut = lumaC + dL (no mean x strength)
    float gv = 0.0;
    if (GradHead() > 0.0)
    {
        float u = max(intensity * 0.5, 0.0);
        gv = (u <= 0.4) ? 1.75 * u : min(0.7 + (u - 0.4) * (0.5 / 0.6), 1.2);
        float gx = (t1.x - t0.w) * 0.5;
        float gy = (t1.z - t0.y) * 0.5;
        r = tanh(r) * 0.5 * (abs(gx) + abs(gy)) * (gv / 0.4);
    }

    // Combined contrast limiters: merges HighContrast and HighContrastMin into a single FP32 division
    float hcDenom = 1.0;
    if (HighContrast() > 0.0)
    {
        float hq = (range * inv) * (1.0 / HighContrast());
        // HighContrastAdapt() > 0 (user 2026-12-06): strength-adaptive, x (strength / 2) inside the term (full hc at
        // strength 2)
        float hw = (HighContrastAdapt() > 0.0) ? ((GradHead() > 0.0) ? gv : (intensity * StrengthScale()) * 0.5) : 1.0;
        hcDenom = mad(hw, hq * hq, 1.0);
    }

    if (HighContrastMin() > 0.0)
    {
        // r / (hcDenom * (1 + (a / b)^2)) == r * b^2 / (hcDenom * (b^2 + a^2))
        float a = max(mean - mn, 0.0);
        float b = max(mn, kEps) * HighContrastMin();
        float b2 = b * b;
        r *= b2 / (hcDenom * (b2 + a * a));
    }
    else if (HighContrast() > 0.0)
    {
        r /= hcDenom;
    }

    float lumaOut =
        (GradHead() > 0.0)
            ? lumaC + r
            : lumaC +
                  r * mean * (intensity * StrengthScale()); // per-model scale: the slider top = the model's best point

    // Clamp to the neighbourhood range, overshoot K per model (0: none beyond the [min, max])
    float spread = ClampK() * range;
    // ClampLowRel(): below the min only K x min(range, min), no dark rings next to bright objects
    float spreadLo = ClampLowRel() ? ClampK() * min(range, mn) : spread;
    // LowP() > 0: contrast-aware undershoot, x (min / max) ** LowP(): avoid SFU pow() for LowP == 4
    float lp = LowP();
    if (lp == 4.0)
    {
        float lr = mn / max(mx, kEps);
        float lr2 = lr * lr;
        spreadLo *= lr2 * lr2;
    }
    else if (lp > 0.0)
    {
        spreadLo *= pow(mn / max(mx, kEps), lp);
    }
    lumaOut = clamp(lumaOut, mn - spreadLo, mx + spread);

    if (flat)
        lumaOut = lumaC;

    [branch] if (ViewMode != 0)
    {
        // Debug: sharpening map, the relative luma change around 0.5
        if (ViewMode == 1)
        {
            float m = 0.5 + (lumaOut - lumaC) * inv;
            Dest[p] = float4(m, m, m, source.a);
            return;
        }

        // Debug: change magnitude, |relative luma change| x 4
        if (ViewMode == 2)
        {
            float m = saturate(abs(lumaOut - lumaC) * inv * 4.0);
            Dest[p] = float4(m, m, m, source.a);
            return;
        }
    }

    // Colour: scale rgb by the luma ratio (keeps hue). Near black, or where luma is ~0 next to a large channel (wide
    // gamut), add the luma change instead, blended over kRatioT .. 2 * kRatioT of the largest channel. The blend
    // weight is > 0 only where lumaC > kEps, so the ratio there divides by lumaC itself
    float3 absC = abs(c);
    float maxC = max(absC.r, max(absC.g, absC.b));
    float ratioWeight = saturate(lumaC / max(kRatioT * maxC, kEps) - 1.0);
    float3 added = c + (lumaOut - lumaC);
    float3 scaled = c * (lumaOut / max(lumaC, kEps));

    // Nothing goes below the input's own negative (wide gamut) values, or below 0 for the rest
    float3 outColor = max(lerp(added, scaled, ratioWeight), min(c, 0.0));

    if (Debug > 0 && DynamicSharpenEnabled > 0)
        outColor = ApplyMasDebugTint(outColor, Sharpness, intensity);

    if (ClampOutput > 0)
        outColor = saturate(outColor);

    Dest[p] = float4(outColor, source.a);
}
