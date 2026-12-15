package com.mcjosh.lumen;

import java.util.stream.IntStream;

/**
 * Colour and vignetting fix for the 108MP remosaic still of vili camera 0. In dim, warm light the
 * HAL's full-resolution path leaves the corners too red at the bottom and top-left, too green on
 * the right and darker than its own 12MP path; in daylight the two paths agree
 * (docs/device-results.md E25).
 *
 * <p>The gains were measured on a flat field: two 108MP shots against two 12MP shots of white
 * paper over the lens, dim room light (AsShotNeutral 0.69/1/0.49; the 108MP shots at 1/14 s and
 * ISO 800 plus boost, about 6000 in all: EV -0.5), 2026-12-15, fitted as a 17x13 bilinear grid
 * whose nodes sit on the image edges (tools/calib: flatmap.py, maketable.py). Per node, linear
 * gains kR, kG, kB make the 108MP output match the 12MP output, normalised to the central fifth
 * of the frame. Colour (kR/kG, kB/kG) is applied fully; brightness (kG) only at
 * {@link #LUMA_STRENGTH} in log terms, at most {@link #MAX_LUMA_GAIN}: on the flat field the light
 * falls off with position, so its brightness gap mixes vignetting with the two paths' different
 * tone curves, and a real scene in the same light shows about a quarter of it as positional.
 *
 * <p>The same flat field in daylight (AsShotNeutral 0.60/1/0.68, EV 7.3) needs no fix: there the
 * table would add the error it removes in room light. {@link #weight} therefore scales the whole
 * fix (in log terms) from 1 in conditions like the calibration to 0 in brighter, cooler light, by
 * white balance and by light level, as the product of the two: a fix where none is needed does
 * more harm than a partial one. Flat fields in four lights set its ends: dim lamp light (1),
 * dim window-and-room light at EV -1.3 (needs 0.8-1), window light at EV 3.5 (needs about 0.15)
 * and daylight at EV 7.3 (none); a busy room-light scene at EV 0.75 needs 0.8-1.
 *
 * <p>The fix runs on the JFIF YCbCr frame (NV21) before the JPEG encode, in the gamma domain: a
 * linear gain k is applied as k^(1/2.2) to R'G'B'. Colour fades out as a pixel nears clipping, so
 * blown highlights stay neutral. tools/calib/applyfix.py is the reference implementation.
 */
final class HiresShading {
    private HiresShading() { }

    /** The output this table was measured on. */
    static final int WIDTH = 12000, HEIGHT = 9000;

    /**
     * Brightness share of the flat-field gain (log terms, at weight 1). In a busy room-light scene
     * against the 12MP path the flat-field brightness pattern shows with a coefficient of
     * 0.22-0.35, and that scene's weight is 0.84 (E25); erring low keeps corner noise down.
     */
    static final float LUMA_STRENGTH = 0.3f;
    static final float MAX_LUMA_GAIN = 2f;
    static final float GAMMA = 2.2f;
    /** Colour correction is full up to this R'G'B' maximum and gone at FADE_HI. */
    static final float FADE_LO = 215f, FADE_HI = 250f;

    /**
     * White balance, as ln(gainR / gainB) of the still's COLOR_CORRECTION_GAINS: the calibration's
     * room light (full fix) and daylight (no fix). Warmer light has the lower value.
     */
    static final float WB_ROOM = -0.33f, WB_DAYLIGHT = 0.13f;
    /**
     * Light level as the still's EV at ISO 100: full fix at the calibration's room light, none
     * from EV_NONE up (window light at EV 3.5 needed only about 0.15 of the fix).
     */
    static final float EV_ROOM = -0.5f, EV_NONE = 5f;
    /** Below this weight the fix is skipped. */
    static final float MIN_WEIGHT = 0.02f;

    static final int GX = 17, GY = 13;
    private static final float[] K_R = {
            0.9628f, 0.9418f, 1.0030f, 0.9935f, 1.0171f, 0.9630f, 1.1050f, 1.0515f, 1.1236f, 1.1327f, 1.1319f, 1.1246f, 1.1958f, 1.2746f, 1.2931f, 1.4011f, 1.2596f,
            0.9835f, 0.9321f, 1.0089f, 0.9915f, 1.0033f, 0.9770f, 1.0639f, 1.0235f, 1.1088f, 1.0945f, 1.1190f, 1.1567f, 1.1465f, 1.2487f, 1.2854f, 1.3586f, 1.3472f,
            1.0396f, 0.9686f, 1.0047f, 0.9842f, 0.9993f, 0.9928f, 1.0277f, 1.0339f, 1.0670f, 1.0629f, 1.1001f, 1.1186f, 1.1335f, 1.1875f, 1.2127f, 1.2877f, 1.2780f,
            1.0095f, 0.9923f, 0.9921f, 1.0225f, 0.9860f, 1.0049f, 1.0316f, 1.0063f, 1.0417f, 1.0662f, 1.0676f, 1.1074f, 1.1416f, 1.1950f, 1.2317f, 1.2751f, 1.2799f,
            0.9545f, 1.0429f, 1.0215f, 1.0064f, 1.0096f, 1.0215f, 1.0122f, 1.0364f, 1.0228f, 1.0307f, 1.0688f, 1.0789f, 1.0994f, 1.1483f, 1.1963f, 1.2418f, 1.2325f,
            0.9981f, 1.0156f, 1.0061f, 1.0213f, 1.0124f, 0.9935f, 0.9991f, 0.9826f, 1.0019f, 1.0192f, 1.0410f, 1.0782f, 1.0935f, 1.1090f, 1.1819f, 1.2016f, 1.2826f,
            1.0604f, 1.0324f, 1.0405f, 1.0186f, 1.0080f, 1.0130f, 0.9876f, 1.0077f, 0.9857f, 1.0054f, 1.0275f, 1.0656f, 1.0722f, 1.1199f, 1.0999f, 1.2171f, 1.2671f,
            1.0226f, 1.0397f, 0.9929f, 1.0352f, 1.0039f, 1.0073f, 0.9967f, 0.9813f, 0.9913f, 0.9970f, 1.0289f, 1.0465f, 1.0758f, 1.0919f, 1.1253f, 1.1831f, 1.2388f,
            1.0351f, 1.0675f, 1.0607f, 1.0038f, 1.0049f, 1.0368f, 1.0042f, 1.0091f, 1.0009f, 1.0270f, 1.0526f, 1.0624f, 1.0659f, 1.1029f, 1.1332f, 1.2138f, 1.3258f,
            1.0873f, 1.0147f, 1.0060f, 0.9856f, 0.9812f, 0.9772f, 0.9944f, 1.0026f, 1.0134f, 1.0216f, 1.0409f, 1.0439f, 1.0790f, 1.0719f, 1.1385f, 1.2028f, 1.3078f,
            1.1121f, 1.0393f, 1.0257f, 1.0011f, 0.9827f, 0.9957f, 0.9926f, 1.0129f, 1.0029f, 1.0374f, 1.0369f, 1.0222f, 1.0392f, 1.1235f, 1.1673f, 1.2660f, 1.3846f,
            1.1149f, 1.0780f, 1.0098f, 0.9789f, 0.9924f, 1.0208f, 1.0181f, 1.0085f, 1.0209f, 1.0110f, 1.0410f, 1.0269f, 1.0492f, 1.0887f, 1.1903f, 1.3378f, 1.4052f,
            1.2158f, 1.0637f, 0.9767f, 0.9796f, 0.9352f, 0.9613f, 0.9310f, 0.9726f, 0.9394f, 1.0036f, 0.9707f, 1.0333f, 1.0263f, 1.0829f, 1.0995f, 1.2807f, 1.4988f,
    };
    private static final float[] K_G = {
            1.1293f, 1.0354f, 1.0814f, 1.0646f, 1.0473f, 1.0069f, 1.0505f, 1.0303f, 1.0961f, 1.0744f, 1.0972f, 1.1189f, 1.1568f, 1.2010f, 1.2337f, 1.3742f, 1.5334f,
            1.0834f, 1.0457f, 1.0739f, 1.0591f, 1.0425f, 1.0086f, 1.0446f, 1.0195f, 1.0595f, 1.0661f, 1.0825f, 1.1048f, 1.1512f, 1.1881f, 1.2225f, 1.3295f, 1.4615f,
            1.0721f, 1.0549f, 1.0491f, 1.0468f, 1.0231f, 1.0227f, 1.0225f, 1.0113f, 1.0260f, 1.0430f, 1.0501f, 1.0874f, 1.1125f, 1.1612f, 1.1953f, 1.2920f, 1.3477f,
            1.0770f, 1.0445f, 1.0547f, 1.0354f, 1.0233f, 1.0138f, 1.0146f, 1.0022f, 1.0148f, 1.0290f, 1.0390f, 1.0724f, 1.0950f, 1.1351f, 1.1885f, 1.2410f, 1.3718f,
            1.0818f, 1.0718f, 1.0546f, 1.0298f, 1.0208f, 1.0101f, 0.9959f, 0.9927f, 1.0068f, 1.0097f, 1.0329f, 1.0497f, 1.0912f, 1.1284f, 1.1673f, 1.2602f, 1.3117f,
            1.0781f, 1.0658f, 1.0412f, 1.0234f, 1.0056f, 1.0018f, 0.9946f, 0.9924f, 0.9974f, 1.0005f, 1.0216f, 1.0288f, 1.0690f, 1.1229f, 1.1630f, 1.2286f, 1.3246f,
            1.0839f, 1.0925f, 1.0706f, 1.0396f, 1.0135f, 1.0118f, 0.9931f, 0.9866f, 0.9945f, 1.0109f, 1.0167f, 1.0527f, 1.0818f, 1.1245f, 1.1589f, 1.2344f, 1.3319f,
            1.0951f, 1.0921f, 1.0790f, 1.0460f, 1.0211f, 1.0108f, 1.0003f, 1.0031f, 0.9948f, 1.0041f, 1.0295f, 1.0455f, 1.0854f, 1.1207f, 1.1650f, 1.2425f, 1.3282f,
            1.1248f, 1.0966f, 1.0857f, 1.0751f, 1.0388f, 1.0215f, 1.0168f, 1.0129f, 1.0123f, 1.0175f, 1.0341f, 1.0619f, 1.0904f, 1.1326f, 1.1721f, 1.2677f, 1.3386f,
            1.1601f, 1.1283f, 1.0898f, 1.1006f, 1.0610f, 1.0511f, 1.0186f, 1.0199f, 1.0189f, 1.0327f, 1.0536f, 1.0773f, 1.1126f, 1.1450f, 1.2058f, 1.2852f, 1.4110f,
            1.2018f, 1.1639f, 1.1294f, 1.1010f, 1.0844f, 1.0778f, 1.0522f, 1.0496f, 1.0496f, 1.0508f, 1.0773f, 1.0976f, 1.1428f, 1.1513f, 1.2257f, 1.3318f, 1.4610f,
            1.3370f, 1.2031f, 1.1595f, 1.1297f, 1.1016f, 1.1044f, 1.0873f, 1.0784f, 1.0841f, 1.0864f, 1.1182f, 1.1515f, 1.1793f, 1.2457f, 1.2978f, 1.4030f, 1.7020f,
            1.4986f, 1.2796f, 1.1968f, 1.1377f, 1.1102f, 1.1162f, 1.0959f, 1.0869f, 1.0834f, 1.1013f, 1.1153f, 1.1665f, 1.1832f, 1.2447f, 1.3454f, 1.5426f, 2.1686f,
    };
    private static final float[] K_B = {
            1.0304f, 0.9210f, 0.9676f, 0.9675f, 1.0003f, 0.9608f, 1.0873f, 1.0059f, 1.1424f, 1.1530f, 1.1401f, 1.1848f, 1.2222f, 1.4442f, 1.4703f, 1.6949f, 1.5932f,
            1.0245f, 0.9635f, 1.0237f, 0.9959f, 0.9983f, 0.9793f, 1.1032f, 1.0203f, 1.1400f, 1.1456f, 1.1487f, 1.1742f, 1.3020f, 1.4858f, 1.5466f, 1.7448f, 1.5424f,
            1.0417f, 0.9866f, 0.9529f, 0.9849f, 0.9541f, 0.9809f, 1.0582f, 1.0331f, 1.0971f, 1.0671f, 1.1059f, 1.1336f, 1.2588f, 1.3745f, 1.5152f, 1.6353f, 1.4718f,
            1.0540f, 0.9974f, 1.0216f, 0.9876f, 1.0093f, 0.9989f, 1.0415f, 1.0162f, 1.0340f, 1.0747f, 1.0876f, 1.1825f, 1.2036f, 1.3327f, 1.4402f, 1.5432f, 1.7093f,
            1.0409f, 1.0652f, 1.0428f, 1.0111f, 0.9873f, 1.0173f, 0.9998f, 1.0586f, 1.0514f, 1.0407f, 1.0692f, 1.1235f, 1.1918f, 1.3271f, 1.4124f, 1.5879f, 1.5535f,
            1.0517f, 1.0365f, 1.0256f, 0.9975f, 0.9549f, 0.9910f, 1.0215f, 0.9776f, 0.9845f, 1.0128f, 1.0556f, 1.0850f, 1.1382f, 1.2591f, 1.3763f, 1.5583f, 1.6229f,
            1.1150f, 1.0851f, 1.0502f, 1.0213f, 0.9749f, 1.0213f, 1.0053f, 0.9811f, 0.9720f, 1.0217f, 1.0327f, 1.0875f, 1.1734f, 1.1765f, 1.3400f, 1.4404f, 1.6182f,
            1.0772f, 1.1111f, 1.0553f, 1.0417f, 1.0151f, 1.0073f, 1.0118f, 1.0017f, 0.9988f, 0.9958f, 1.0531f, 1.0936f, 1.1108f, 1.2424f, 1.3310f, 1.5043f, 1.6391f,
            1.2292f, 1.0936f, 1.0981f, 1.0476f, 1.0528f, 1.0411f, 1.0118f, 1.0171f, 1.0246f, 1.0473f, 1.0544f, 1.0871f, 1.1592f, 1.2460f, 1.3645f, 1.4817f, 1.6493f,
            1.2674f, 1.1820f, 1.0936f, 1.0326f, 1.0242f, 1.0559f, 1.0206f, 1.0488f, 1.0549f, 1.0756f, 1.0783f, 1.1051f, 1.2248f, 1.2533f, 1.3669f, 1.5591f, 1.7861f,
            1.2407f, 1.1543f, 1.1134f, 1.0861f, 1.0310f, 1.0325f, 1.0583f, 1.0277f, 1.0552f, 1.0323f, 1.0884f, 1.1220f, 1.1966f, 1.2741f, 1.4124f, 1.6033f, 1.6842f,
            1.3724f, 1.2694f, 1.1396f, 1.0837f, 1.0625f, 1.0505f, 1.0761f, 1.0497f, 1.0846f, 1.1005f, 1.1640f, 1.1563f, 1.2640f, 1.3639f, 1.5213f, 1.7258f, 2.0436f,
            1.5210f, 1.2816f, 1.1183f, 1.1141f, 1.1005f, 1.0415f, 1.1018f, 1.0843f, 1.0111f, 1.1233f, 1.0417f, 1.2743f, 1.1708f, 1.3537f, 1.3633f, 1.6645f, 2.2626f,
    };

    /** Per node, gamma domain, at full weight: ln of the brightness and R/G, B/G colour gains. */
    private static final float[] LN_G = new float[GX * GY], LN_R = new float[GX * GY], LN_B = new float[GX * GY];

    static {
        for (int i = 0; i < GX * GY; i++) {
            LN_G[i] = (float) (LUMA_STRENGTH * Math.log(Math.min(K_G[i], MAX_LUMA_GAIN)) / GAMMA);
            LN_R[i] = (float) (Math.log(K_R[i] / K_G[i]) / GAMMA);
            LN_B[i] = (float) (Math.log(K_B[i] / K_G[i]) / GAMMA);
        }
    }

    /**
     * How much of the fix a still needs, 0..1: the product of where its white balance and its
     * light level sit between no fix (0) and the calibration's room light (1), each linear and
     * clamped. {@code gainR}, {@code gainB}: COLOR_CORRECTION_GAINS; {@code ev100}: the scene's
     * EV at ISO 100, log2(N^2 / t) - log2(ISO / 100). Missing (NaN), infinite or non-positive
     * inputs give 0.
     */
    static float weight(float gainR, float gainB, float ev100) {
        if (!(gainR > 0) || !(gainB > 0) || !Float.isFinite(gainR) || !Float.isFinite(gainB)
                || !Float.isFinite(ev100)) {
            return 0;
        }
        float wb = (float) Math.log(gainR / gainB);
        return ramp(wb, WB_DAYLIGHT, WB_ROOM) * ramp(ev100, EV_NONE, EV_ROOM);
    }

    /** 0 at {@code zeroAt}, 1 at {@code oneAt}, linear between, clamped outside. */
    private static float ramp(float v, float zeroAt, float oneAt) {
        return Math.min(1f, Math.max(0f, (v - zeroAt) / (oneAt - zeroAt)));
    }

    /** True when {@code w x h} is the output the table was measured on. */
    static boolean calibratedFor(int w, int h) {
        return w == WIDTH && h == HEIGHT;
    }

    /**
     * Corrects an NV21 frame in place (Y plane, then interleaved V/U at half resolution) with the
     * fix scaled to {@code weight} (see {@link #weight}; 1 is the calibration). The table is in
     * normalised coordinates, so any even size works, but it only describes the
     * {@link #calibratedFor} output.
     */
    static void apply(byte[] nv21, int w, int h, float weight) {
        // This shot's gamma-domain gains per node.
        final float[] sGn = new float[GX * GY], cRn = new float[GX * GY], cBn = new float[GX * GY];
        for (int i = 0; i < GX * GY; i++) {
            sGn[i] = (float) Math.exp(weight * LN_G[i]);
            cRn[i] = (float) Math.exp(weight * LN_R[i]);
            cBn[i] = (float) Math.exp(weight * LN_B[i]);
        }
        final int cw = w / 2, ch = h / 2;
        // Horizontal interpolation, shared by every row: node index and weight per chroma column.
        final int[] x0 = new int[cw];
        final float[] tx = new float[cw];
        for (int bx = 0; bx < cw; bx++) {
            float fx = (2f * bx + 1f) / w * (GX - 1);
            int i = Math.min(GX - 2, (int) fx);
            x0[bx] = i;
            tx[bx] = fx - i;
        }
        IntStream.range(0, ch).parallel().forEach(by -> correctRow(nv21, w, h, by, x0, tx, sGn, cRn, cBn));
    }

    private static void correctRow(byte[] nv21, int w, int h, int by, int[] x0, float[] tx,
            float[] sGn, float[] cRn, float[] cBn) {
        float fy = (2f * by + 1f) / h * (GY - 1);
        int y0 = Math.min(GY - 2, (int) fy);
        float ty = fy - y0;
        // This row's values at every node column (vertical interpolation once per row).
        float[] sg = new float[GX], cr = new float[GX], cb = new float[GX];
        for (int i = 0; i < GX; i++) {
            int a = y0 * GX + i, b = a + GX;
            sg[i] = sGn[a] + ty * (sGn[b] - sGn[a]);
            cr[i] = cRn[a] + ty * (cRn[b] - cRn[a]);
            cb[i] = cBn[a] + ty * (cBn[b] - cBn[a]);
        }
        final float span = FADE_HI - FADE_LO;
        int row0 = 2 * by * w, row1 = row0 + w, uv = w * h + by * w;
        for (int bx = 0, cw = w / 2; bx < cw; bx++) {
            int i = x0[bx];
            float t = tx[bx];
            float sG = sg[i] + t * (sg[i + 1] - sg[i]);
            float cR = cr[i] + t * (cr[i + 1] - cr[i]);
            float cB = cb[i] + t * (cb[i + 1] - cb[i]);
            int vi = uv + 2 * bx;
            float crv = (nv21[vi] & 0xff) - 128f, cbv = (nv21[vi + 1] & 0xff) - 128f;
            float dR = 1.402f * crv, dG = -0.344136f * cbv - 0.714136f * crv, dB = 1.772f * cbv;
            float rs = 0, gs = 0, bs = 0;
            for (int k = 0; k < 4; k++) {
                int p = ((k & 2) == 0 ? row0 : row1) + 2 * bx + (k & 1);
                float y = nv21[p] & 0xff;
                float r = y + dR, g = y + dG, b = y + dB;
                float m = Math.max(r, Math.max(g, b));
                float f = Math.min(1f, Math.max(0f, (FADE_HI - m) / span));
                r *= sG * (1f + f * (cR - 1f));
                g *= sG;
                b *= sG * (1f + f * (cB - 1f));
                nv21[p] = clamp(0.299f * r + 0.587f * g + 0.114f * b);
                rs += r; gs += g; bs += b;
            }
            nv21[vi] = clamp((0.5f * rs - 0.418688f * gs - 0.081312f * bs) * 0.25f + 128f);
            nv21[vi + 1] = clamp((-0.168736f * rs - 0.331264f * gs + 0.5f * bs) * 0.25f + 128f);
        }
    }

    private static byte clamp(float v) {
        int i = (int) (v + 0.5f);
        return (byte) (i < 0 ? 0 : Math.min(255, i));
    }
}
