
/*
 *  M10/M20
 *
 *  compile:
 *      gcc -c demod_mod.c
 *      gcc m10m20mod.c demod_mod.o -lm -o m10m20
 *
 *  author: zilog80
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#ifdef CYGWIN
  #include <fcntl.h>  // cygwin: _setmode()
  #include <io.h>
#endif

// optional JSON "version"
//  (a) set global
//      gcc -DVERSION_JSN [-I<inc_dir>] ...
#ifdef VERSION_JSN
  #include "version_jsn.h"
#endif
// or
//  (b) set local compiler option, e.g.
//      gcc -DVER_JSN_STR=\"0.0.2\" ...


#include "demod_mod.h"


typedef struct {
    i8_t vbs;  // verbose output
    i8_t raw;  // raw frames
    i8_t crc;  // CRC check output
    i8_t ecc;  // M10/M20: no ECC
    i8_t sat;  // GPS sat data
    i8_t ptu;  // PTU: temperature
    i8_t inv;
    i8_t aut;
    i8_t col;  // colors
    i8_t jsn;  // JSON output (auto_rx)
    i8_t slt;  // silent (only raw/json)
} option_t;


// ? 9600 baud M20 <-> 9616 baud M10 ?
#define BAUD_M10   9615  // 9614..9616
#define BAUD_M20   9600  // 9600..9604

/* -------------------------------------------------------------------------- */

/*
Header = Sync-Header + Sonde-Header:
1100110011001100 1010011001001100  1101010011010011 0100110101010101 0011010011001100
uudduudduudduudd ududduuddudduudd  uudududduududduu dudduudududududu dduududduudduudd (oder:)
dduudduudduudduu duduudduuduudduu  ddududuudduduudd uduuddududududud uudduduudduudduu (komplement)
 0 0 0 0 0 0 0 0  1 1 - - - 0 0 0   0 1 1 0 0 1 0 0  1 0 0 1 1 1 1 1  0 0 1 0 0 0 0 0
*/

#define BITS 8
#define HEADLEN 32  // HEADLEN+HEADOFS=32 <= strlen(header)
#define HEADOFS  0
                 // Sync-Header (raw)               // Sonde-Header (bits)
//char head[] = "11001100110011001010011001001100"; //"0110010010011111"; // M10: 64 9F  (M2K2: 64 8F)
                                                    //"0111011010011111"; // M10: 76 9F , w/ aux-data
                                                    //"0110010001001001"; // M10-dop: 64 49
                                                    //"0110010010101111"; // M10+: 64 AF w/ gtop-GPS
                                                    //"0100010100100000"; // M20: 45 20 (baud=9600)
                                                    //"0110011010011111"; // M10: 66 9F (baud=9600)
static char rawheader[] = "10011001100110010100110010011001";

#define FRAME_LEN       (100+1)   // 0x64+1
#define BITFRAME_LEN    (FRAME_LEN*BITS)

#define AUX_LEN          64
#define BITAUX_LEN      (AUX_LEN*BITS)


#define t_M2K2     0x8F
#define t_M10      0x9F
#define t_M10dub   0x49
#define t_M10plus  0xAF
#define t_M20      0x20

typedef struct {
    ui32_t gps_cnt;
    ui8_t cnt;
    ui8_t _diffcnt;
    int week; int tow_ms; int gpssec;
    int jahr; int monat; int tag;
    int wday;
    int std; int min; float sek;
    double lat; double lon; double alt;
    double vH; double vD; double vV;
    double vx; double vy; double vD2;
    float T;  float RH; float TH; float P;
    float Ti; float batV;
    ui8_t numSV;
    ui8_t utc_ofs;
    ui8_t fwVer;
    char SN[12+4];
    ui8_t SNraw[3+2];
    ui8_t frame_bytes[FRAME_LEN+AUX_LEN+4];
    char frame_bits[BITFRAME_LEN+BITAUX_LEN+8];
    int auxlen; // M10: 0 .. 0x76-0x64 , M20: 0 .. 0x57-0x45 ?
    int jsn_freq;   // freq/kHz (SDR)
    option_t option;
    ui8_t type;
    ui8_t frm_ok;
    ui8_t m10bd9616;
} gpx_t;


/* -------------------------------------------------------------------------- */
#define SECONDS_IN_WEEK  (604800.0)  // 7*86400
/*
 * Convert GPS Week and Seconds to Modified Julian Day.
 * - Adapted from sci.astro FAQ.
 * - Ignores UTC leap seconds.
 */
static void Gps2Date(long GpsWeek, long GpsSeconds, int *Year, int *Month, int *Day) {

    long GpsDays, Mjd;
    long J, C, Y, M;

    GpsDays = GpsWeek * 7 + (GpsSeconds / 86400);
    Mjd = 44244 + GpsDays;

    J = Mjd + 2468570;
    C = 4 * J / 146097;
    J = J - (146097 * C + 3) / 4;
    Y = 4000 * (J + 1) / 1461001;
    J = J - 1461 * Y / 4 + 31;
    M = 80 * J / 2447;
    *Day = J - 2447 * M / 80;
    J = M / 11;
    *Month = M + 2 - (12 * J);
    *Year = 100 * (C - 49) + Y + J;
}
/* -------------------------------------------------------------------------- */

static int bits2bytes(char *bitstr, ui8_t *bytes) {
    int i, bit, d, byteval;
    int bitpos, bytepos;

    bitpos = 0;
    bytepos = 0;

    while (bytepos < FRAME_LEN+AUX_LEN) {

        byteval = 0;
        d = 1;
        for (i = 0; i < BITS; i++) {
            //bit=*(bitstr+bitpos+i); /* little endian */
            bit=*(bitstr+bitpos+7-i);  /* big endian */
            // bit == 'x' ?
            if         (bit == '1')                     byteval += d;
            else /*if ((bit == '0') || (bit == 'x'))*/  byteval += 0;
            d <<= 1;
        }
        bitpos += BITS;
        bytes[bytepos++] = byteval & 0xFF;

    }

    //while (bytepos < FRAME_LEN+AUX_LEN) bytes[bytepos++] = 0;

    return 0;
}

/* -------------------------------------------------------------------------- */

/*
M20

GPS data: Big Endian
PTU/ADC data: little endian

frame[0x0] = framelen        // (0x43,) 0x45
frame[0x1] = 0x20 (type M20)

frame[0x02..0x18]: most important data at beginning (incl. counter + M10check)
frame[0x02..0x03]: ADC RH (incl.555)
frame[0x04..0x05]: ADC Temperatur , frame[0x46]: scale/range ?
frame[0x06..0x07]: ADC RH-Temperature     range: 0:0..4095 , 1:4096..8191 , 2:8192..12287
frame[0x08..0x0A]: GPS altitude
frame[0x0B..0x0E]: GPS hor.Vel. (velE,velN)
frame[0x0F..0x11]: GPS TOW
frame[0x15]:       counter
frame[0x16..0x17]: block check (fwVer < 0x06) ; frame[0x16]: SPI1 P[0] (fwVer >= 0x07), frame[0x17]=0x00
frame[0x18..0x19]: GPS ver.Vel. (velU)
frame[0x1A..0x1B]: GPS week
frame[0x1C..0x1F]: GPS latitude
frame[0x20..0x23]: GPS longitude
frame[0x24..0x25]: SPI1 P[1..2] (if pressure sensor)

frame[0x44..0x45]: frame check
*/

/*
M10 w/ trimble GPS

frame[0x0] = framelen
frame[0x1] = 0x9F (type M10)

init/noGPS: frame[0x2]=0x23
GPS: frame[0x2]=0x20 (GPS trimble pck 0x8F-20 sub-id)

frame[0x02..0x21] = GPS trimble pck 0x8F-20 byte 0..31 (sub-id, vel, tow, lat, lon, alt, fix, NumSV, UTC-ofs, week)
frame[0x22..0x2D] = GPS trimble pck 0x8F-20 byte 32..55:2 (PRN 1..12 only)

Trimble Copernicus II
GPS packet 0x8F-20 (p.138)
byte
0      sub-pck id (always 0x20)
2-3    velE (i16) 0.005m/s
4-5    velN (i16) 0.005m/s
6-7    velU (i16) 0.005m/s
8-11   TOW (ms)
12-15  lat (scale 2^32/360) (i32) -90..90
16-19  lon (scale 2^32/360) (ui32) 0..360 <-> (i32) -180..180
20-23  alt (i32) mm above ellipsoid)
24     bit0: vel-scale (0: 0.005m/s)
26     datum (1: WGS-84)
27     fix: bit0(0:valid fix, 1:invalid fix), bit2(0:3D, 1:2D)
28     numSVs
29     UTC offset = (GPS - UTC) sec
30-31  GPS week
32+2*n PRN_(n+1), bit0-5

frame[0x32..0x5C] sensors (rel.hum., temp.)
frame[0x5D..0x61] SN
frame[0x62] counter
frame[0x63..0x64] check  (AUX len=0x76: frame[0x63..0x74], frame[0x75..0x76])


6449/10sec-frame:
GPS trimble pck 0x47 (signal levels): numSats sat1 lev1 sat2 lev2 ..
frame[0x0] = framelen
frame[0x1] = 0x49
frame[0x2] = numSats (max 12)
frame[0x3+2*n] = PRN_(n+1)
frame[0x4+2*n] = signal level (float32 -> i8-byte level)

*/
/*
M10 w/  Sierra Wireless  Airprime X1110
 -> Trimble Copernicus II
*/


//#define stdFLEN       0x45  // pos[0]=0x45  // M20: 0x45 (0x43)  M10: 0x64

//M20
#define m20stdFLEN       0x45  // pos[0]=0x45  // M20: 0x45 (0x43)  M10: 0x64
#define pos_m20GPSTOW    0x0F  // 3 byte
#define pos_m20GPSlat    0x1C  // 4 byte
#define pos_m20GPSlon    0x20  // 4 byte
#define pos_m20GPSalt    0x08  // 3 byte
//#define pos_GPSsats    0xXX  // 1 byte
//#define pos_GPSutc     0xXX  // 1 byte
#define pos_m20GPSweek   0x1A  // 2 byte
//Velocity East-North-Up (ENU)
#define pos_m20GPSvE     0x0B  // 2 byte
#define pos_m20GPSvN     0x0D  // 2 byte
#define pos_m20GPSvU     0x18  // 2 byte

#define pos_m20SN        0x12  // 3 byte
#define pos_m20CNT       0x15  // 1 byte
#define pos_m20BlkChk    0x16  // 2 byte
#define pos_m20stdFW     0x43  // 1 byte
#define pos_m20stdCheck  (m20stdFLEN-1)  // 2 byte

#define len_BlkChk    0x16 // frame[0x02..0x17] , incl. chk16

#define m10stdFLEN        0x64  // pos[0]=0x64
// Trimble GPS
#define pos_m10GPSTOW     0x0A  // 4 byte
#define pos_m10GPSlat     0x0E  // 4 byte
#define pos_m10GPSlon     0x12  // 4 byte
#define pos_m10GPSalt     0x16  // 4 byte
#define pos_m10GPSsats    0x1E  // 1 byte
#define pos_m10GPSutc     0x1F  // 1 byte
#define pos_m10GPSweek    0x20  // 2 byte
//Velocity East-North-Up (ENU)
#define pos_m10GPSvE      0x04  // 2 byte
#define pos_m10GPSvN      0x06  // 2 byte
#define pos_m10GPSvU      0x08  // 2 byte

#define pos_m10SN         0x5D  // 2+3 byte
#define pos_m10CNT        0x62  // 1 byte
#define pos_m10Check     (m10stdFLEN-1)  // 2 byte

// Gtop GPS
#define pos_gtopGPSlat    0x04  // 4 byte
#define pos_gtopGPSlon    0x08  // 4 byte
#define pos_gtopGPSalt    0x0C  // 3 byte
#define pos_gtopGPSvE     0x0F  // 2 byte
#define pos_gtopGPSvN     0x11  // 2 byte
#define pos_gtopGPSvU     0x13  // 2 byte
#define pos_gtopGPStime   0x15  // 3 byte
#define pos_gtopGPSdate   0x18  // 3 byte


#define ANSI_COLOR_RED     "\x1b[31m"
#define ANSI_COLOR_GREEN   "\x1b[32m"
#define ANSI_COLOR_YELLOW  "\x1b[33m"
#define ANSI_COLOR_BLUE    "\x1b[34m"
#define ANSI_COLOR_MAGENTA "\x1b[35m"
#define ANSI_COLOR_CYAN    "\x1b[36m"
#define ANSI_COLOR_RESET   "\x1b[0m"

#define XTERM_COLOR_BROWN   "\x1b[38;5;94m"  // 38;5;{0..255}m

#define col_Mtype      "\x1b[38;5;250m" // 1 byte
#define col_GPSweek    "\x1b[38;5;20m"  // 2 byte
#define col_GPSTOW     "\x1b[38;5;27m"  // 4/3 byte
#define col_GPSdate    "\x1b[38;5;94m" //111
#define col_GPSlat     "\x1b[38;5;34m"  // 4 byte
#define col_GPSlon     "\x1b[38;5;70m"  // 4 byte
#define col_GPSalt     "\x1b[38;5;82m"  // 4/3 byte
#define col_GPSvel     "\x1b[38;5;36m"  // 6 byte
#define col_SN         "\x1b[38;5;58m"  // 3 byte
#define col_CNT        "\x1b[38;5;172m" // 1 byte
#define col_Check      "\x1b[38;5;11m"  // 2 byte
#define col_TXT        "\x1b[38;5;244m"
#define col_FRTXT      "\x1b[38;5;244m"
#define col_CSok       "\x1b[38;5;2m"
#define col_CSoo       "\x1b[38;5;220m"
#define col_CSno       "\x1b[38;5;1m"
#define col_CNST       "\x1b[38;5;58m"  // 3 byte
#define col_ptuP       "\x1b[38;5;180m"
#define col_ptuT       "\x1b[38;5;110m"
#define col_ptuU       "\x1b[38;5;120m"
#define col_ptuTH      "\x1b[38;5;115m"

/*
$ for code in  {0..255}
> do echo -e "\e[38;5;${code}m"'\\e[38;5;'"$code"m"\e[0m"
> done
*/

#define COLOPT(tcol)  ((gpx->option.col)?(tcol):(""))

/* -------------------------------------------------------------------------- */
//
// M10, M20 GPS

static int get_GPSweek(gpx_t *gpx) {
    int i;
    int pos = 0;
    int gpsweek;

    if (gpx->type == t_M10)
    {
        gpx->numSV   = gpx->frame_bytes[pos_m10GPSsats];
        gpx->utc_ofs = gpx->frame_bytes[pos_m10GPSutc];
    }

    pos = (gpx->type == t_M20) ? pos_m20GPSweek : pos_m10GPSweek;
    gpsweek = (gpx->frame_bytes[pos] << 8) + gpx->frame_bytes[pos+1];
    if (gpsweek > 4000) return -1;

    // Trimble Copernicus II WNRO  (AirPrime XM1110 OK)
    if (gpsweek < 1304 /*2005-01-02*/ ) gpsweek += 1024;

    gpx->week = gpsweek;

    return 0;
}

//char weekday[7][3] = { "So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"};
static char weekday[7][4] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};

static int get_GPStime(gpx_t *gpx) {
//    int NB = (gpx->type == t_M20) ? 3 : 4;
    int pos = 0;
    int i, ret = 0;
    int gpstime, day;
    int ms = 0;
    double sec_gps0 = 0.0;

    gpstime = 0;
    if (gpx->type == t_M20) {
        for (i = 0; i < 3; i++) {
            gpstime |= gpx->frame_bytes[pos_m20GPSTOW + i] << (8*(2-i));
        }
        gpx->tow_ms = gpstime*1000;
        ms = 0;
    }
    else {
        gpstime = 0;
        for (i = 0; i < 4; i++) {
            gpstime |= gpx->frame_bytes[pos_m10GPSTOW + i] << (8*(3-i));
        }
        gpx->tow_ms = gpstime;
        ms = gpstime % 1000;
        gpstime /= 1000;
    }

    gpx->gpssec = gpstime;

    day = gpstime / (24 * 3600);
    if ((day < 0) || (day > 6)) return -1;

    gpstime %= (24*3600);

    gpx->wday = day;
    gpx->std =  gpstime/3600;
    gpx->min = (gpstime%3600)/60;
    gpx->sek =  gpstime%60 + ms/1000.0;


    ret = get_GPSweek(gpx);
    if (ret) return ret;

    pos = (gpx->type == t_M20) ? pos_m20CNT : pos_m10CNT;
    sec_gps0 = (double)gpx->week*SECONDS_IN_WEEK + gpx->tow_ms/1e3;
    gpx->gps_cnt = (ui32_t)(sec_gps0+0.5);
    gpx->cnt = gpx->frame_bytes[pos];
    gpx->_diffcnt = (ui8_t)(gpx->gps_cnt - gpx->cnt);

    return 0;
}

static double B60B60 = (1<<30)/90.0; // 2^32/360 = 2^30/90 = 0xB60B60.711x // M10
static double GPS_scale_M20 = 1e6; // M20

static int get_GPSpos(gpx_t *gpx) {
    int i;
    int pos = 0;
    int NB = (gpx->type == t_M20) ? 3 : 4;
    int gpsval;
    double GPS_scale = (gpx->type == t_M20) ? GPS_scale_M20 : B60B60;
    double alt_scale = (gpx->type == t_M20) ? 100.0 : 1000.0;

    //pos_GPSlat
    pos = (gpx->type == t_M20) ? pos_m20GPSlat : pos_m10GPSlat;
    gpsval = 0;
    for (i = 0; i < 4; i++) {
        gpsval |= gpx->frame_bytes[pos+i] << (8*(3-i));
    }
    gpx->lat = gpsval / GPS_scale;

    //pos_GPSlon
    pos = (gpx->type == t_M20) ? pos_m20GPSlon : pos_m10GPSlon;
    gpsval = 0;
    for (i = 0; i < 4; i++) {
        gpsval |= gpx->frame_bytes[pos+i] << (8*(3-i));
    }
    gpx->lon = gpsval / GPS_scale;

    //pos_GPSalt
    pos = (gpx->type == t_M20) ? pos_m20GPSalt : pos_m10GPSalt;
    gpsval = 0;
    for (i = 0; i < NB; i++) {
        gpsval |= gpx->frame_bytes[pos+i] << (8*(NB-1-i));
    }
    gpx->alt = gpsval / alt_scale;

    return 0;
}

static int get_GPSvel(gpx_t *gpx) {
    int i;
    int pos = 0;
    short vel16;
    double vx, vy, dir, alpha;
    double vel_scale = (gpx->type == t_M20) ? 100.0 : 200.0;  // M10: m/s -> knots: 1 m/s = 3.6/1.852 kn = 1.94 kn ?

    //pos_GPSvE
    pos = (gpx->type == t_M20) ? pos_m20GPSvE : pos_m10GPSvE;
    vel16 = gpx->frame_bytes[pos] << 8 | gpx->frame_bytes[pos+1];
    vx = vel16 / vel_scale; // ost

    //pos_GPSvN
    pos = (gpx->type == t_M20) ? pos_m20GPSvN : pos_m10GPSvN;
    vel16 = gpx->frame_bytes[pos] << 8 | gpx->frame_bytes[pos+1];
    vy= vel16 / vel_scale; // nord

    gpx->vx = vx;
    gpx->vy = vy;
    gpx->vH = sqrt(vx*vx+vy*vy);
///*
    alpha = atan2(vy, vx)*180/M_PI;  // ComplexPlane (von x-Achse nach links) - GeoMeteo (von y-Achse nach rechts)
    dir = 90-alpha;                  // z=x+iy= -> i*conj(z)=y+ix=re(i(pi/2-t)), Achsen und Drehsinn vertauscht
    if (dir < 0) dir += 360;         // atan2(y,x)=atan(y/x)=pi/2-atan(x/y) , atan(1/t) = pi/2 - atan(t)
    gpx->vD2 = dir;
//*/
    dir = atan2(vx, vy) * 180 / M_PI;
    if (dir < 0) dir += 360;
    gpx->vD = dir;

    //pos_GPSvU
    pos = (gpx->type == t_M20) ? pos_m20GPSvU : pos_m10GPSvU;
    vel16 = gpx->frame_bytes[pos] << 8 | gpx->frame_bytes[pos+1];
    gpx->vV = vel16 / vel_scale;

    return 0;
}

/* -------------------------------------------------------------------------- */
//
// M10+ w/ Gtop

static int get_gtopGPSpos(gpx_t *gpx) {
    int i;
    int val;

    val = 0;
    for (i = 0; i < 4; i++)  val |= gpx->frame_bytes[pos_gtopGPSlat + i] << (8*(3-i));
    gpx->lat = val/1e6;

    val = 0;
    for (i = 0; i < 4; i++)  val |= gpx->frame_bytes[pos_gtopGPSlon + i] << (8*(3-i));
    gpx->lon = val/1e6;

    val = 0;
    for (i = 0; i < 3; i++)  val |= gpx->frame_bytes[pos_gtopGPSalt + i] << (8*(2-i));
    if (val & 0x800000) val -= 0x1000000; // alt: signed 24bit?
    gpx->alt = val/1e2;

    return 0;
}

static int get_gtopGPSvel(gpx_t *gpx) {
    short vel16;
    double vx, vy, vz, dir;

    vel16 = gpx->frame_bytes[pos_gtopGPSvE] << 8 | gpx->frame_bytes[pos_gtopGPSvE + 1];
    vx = vel16 / 1e2; // east

    vel16 = gpx->frame_bytes[pos_gtopGPSvN] << 8 | gpx->frame_bytes[pos_gtopGPSvN + 1];
    vy= vel16 / 1e2; // north

    vel16 = gpx->frame_bytes[pos_gtopGPSvU] << 8 | gpx->frame_bytes[pos_gtopGPSvU + 1];
    vz = vel16 / 1e2; // up

    gpx->vx = vx;
    gpx->vy = vy;
    gpx->vH = sqrt(vx*vx+vy*vy);
    dir = atan2(vx, vy) * 180 / M_PI;
    if (dir < 0) dir += 360;
    gpx->vD = dir;
    gpx->vV = vz;

    return 0;
}

static int get_gtopGPStime(gpx_t *gpx) {
    int i;
    int time;

    time = 0;
    for (i = 0; i < 3; i++)  time |= gpx->frame_bytes[pos_gtopGPStime + i] << (8*(2-i));

    gpx->std =  time/10000;
    gpx->min = (time%10000)/100;
    gpx->sek = (time%100)/1.0;

    return 0;
}

static int get_gtopGPSdate(gpx_t *gpx) {
    int i;
    int date;

    date = 0;
    for (i = 0; i < 3; i++)  date |= gpx->frame_bytes[pos_gtopGPSdate + i] << (8*(2-i));

    gpx->jahr  = 2000 + date%100;
    gpx->monat = (date%10000)/100;
    gpx->tag   =  date/10000;

    return 0;
}

/* -------------------------------------------------------------------------- */

static int get_m10SN(gpx_t *gpx) {
    int i;
    unsigned byte;

    for (i = 0; i < 11; i++) gpx->SN[i] = ' '; gpx->SN[11] = '\0';

    for (i = 0; i < 5; i++) {
        gpx->SNraw[i] = gpx->frame_bytes[pos_m10SN + i];
    }

    byte = gpx->SNraw[2];
    sprintf(gpx->SN, "%1X%02u", (byte>>4)&0xF, byte&0xF);
    byte = gpx->SNraw[3] | (gpx->SNraw[4]<<8);
    sprintf(gpx->SN+3, "-%1X-%1u%04u", gpx->SNraw[0]&0xF, (byte>>13)&0x7, byte&0x1FFF);

    return 0;
}

static int get_m20SN(gpx_t *gpx) {
    int i;
    ui32_t sn24 = (gpx->frame_bytes[pos_m20SN+2]<<16) | (gpx->frame_bytes[pos_m20SN+1]<<8) | gpx->frame_bytes[pos_m20SN];
    ui8_t ym = sn24 & 0x7F;  // #{0x0,..,0x77}=120=10*12
    ui8_t y = ym / 12;
    ui8_t m = (ym % 12)+1; // there is b0=0x69<0x80 from 2018-09-19 ...

    for (i =  0; i < 11; i++) gpx->SN[i] = ' ';  gpx->SN[11] = '\0';
    for (i = 12; i < 15; i++) gpx->SN[i] = '\0'; gpx->SN[15] = '\0';

    for (i = 0; i < 3; i++) {
        gpx->SNraw[i] = gpx->frame_bytes[pos_m20SN + i];
    }

    sprintf(gpx->SN, "%u%02u", y, m);
    sprintf(gpx->SN+3, "-%u-", ((sn24>> 7)&0x7)+1);
    sprintf(gpx->SN+6, "%u",    (sn24>>23)&0x1);
    sprintf(gpx->SN+7, "%04u",  (sn24>>10)&0x1FFF);


    if (sn24 == 0)
    {   // get_GPStime(gpx);
        // replace SN: 001-2-00000 -> 000-0-00000-[_diffcnt]
        sprintf(gpx->SN, "%s", "000-0-00000");
        sprintf(gpx->SN+11, "-%03u", gpx->_diffcnt & 0xFF);
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/*
g : F^n -> F^16      // checksum, linear
g(m||b) = f(g(m),b)

// update checksum
f : F^16 x F^8 -> F^16 linear

010100001000000101000000
001010000100000010100000
000101000010000001010000
000010100001000000101000
000001010000100000010100
100000100000010000001010
000000011010100000000100
100000000101010000000010
000000001000000000000000
000000000100000000000000
000000000010000000000000
000000000001000000000000
000000000000100000000000
000000000000010000000000
000000000000001000000000
000000000000000100000000
*/

static int update_checkM10(int c, ui8_t b) {
    int c0, c1, t, t6, t7, s;

    c1 = c & 0xFF;

    // B
    b  = (b >> 1) | ((b & 1) << 7);
    b ^= (b >> 2) & 0xFF;

    // A1
    t6 = ( c     & 1) ^ ((c>>2) & 1) ^ ((c>>4) & 1);
    t7 = ((c>>1) & 1) ^ ((c>>3) & 1) ^ ((c>>5) & 1);
    t = (c & 0x3F) | (t6 << 6) | (t7 << 7);

    // A2
    s  = (c >> 7) & 0xFF;
    s ^= (s >> 2) & 0xFF;


    c0 = b ^ t ^ s;

    return ((c1<<8) | c0) & 0xFFFF;
}

static int checkM10(ui8_t *msg, int len) {
    int i, cs;  // msg[0] = len+1

    cs = 0;
    for (i = 0; i < len; i++) {
        cs = update_checkM10(cs, msg[i]);
    }

    return cs & 0xFFFF;
}
// checkM10(frame, frame[0]-1) = blk_checkM10(frame[0], frame+1)
static int blk_checkM10(int len, ui8_t *msg) {
    int i, cs;
    ui8_t pre = len & 0xFF; // len(block+chk16)
    cs = 0;

    cs = update_checkM10(cs, pre);

    for (i = 0; i < len-2; i++) {
        cs = update_checkM10(cs, msg[i]);
    }

    return cs & 0xFFFF;
}

/* -------------------------------------------------------------------------- */

static float get_Temp(gpx_t *gpx) {
// NTC-Thermistor Shibaura PB5-41E ?
// T00 = 273.15 +  0.0 , R00 = 15e3
// T25 = 273.15 + 25.0 , R25 = 5.369e3
// B00 = 3450.0 Kelvin // 0C..100C, poor fit low temps
// [  T/C  , R/1e3 ] ( [P__-43]/2.0 ):
// [ -50.0 , 204.0 ]
// [ -45.0 , 150.7 ]
// [ -40.0 , 112.6 ]
// [ -35.0 , 84.90 ]
// [ -30.0 , 64.65 ]
// [ -25.0 , 49.66 ]
// [ -20.0 , 38.48 ]
// [ -15.0 , 30.06 ]
// [ -10.0 , 23.67 ]
// [  -5.0 , 18.78 ]
// [   0.0 , 15.00 ]
// [   5.0 , 12.06 ]
// [  10.0 , 9.765 ]
// [  15.0 , 7.955 ]
// [  20.0 , 6.515 ]
// [  25.0 , 5.370 ]
// [  30.0 , 4.448 ]
// [  35.0 , 3.704 ]
// [  40.0 , 3.100 ]
// -> Steinhart-Hart coefficients (polyfit):
    float p0 = 1.07303516e-03,
          p1 = 2.41296733e-04,
          p2 = 2.26744154e-06,
          p3 = 6.52855181e-08;
// T/K = 1/( p0 + p1*ln(R) + p2*ln(R)^2 + p3*ln(R)^3 )

    // range/scale 0, 1, 2:                        // M10-pcb
    float Rs[3] = { 12.1e3 ,  36.5e3 ,  475.0e3 }; // bias/series
    float Rp[3] = { 1e20   , 330.0e3 , 2000.0e3 }; // parallel, Rp[0]=inf

    ui8_t  scT = 0; // {0,1,2}, range/scale voltage divider
    ui16_t ADC_RT;  // ADC12
    //ui16_t Tcal[2];

    float x, R;
    float T = 0;    // T/Kelvin

    if (gpx->type == t_M20)
    {
        ADC_RT  = (gpx->frame_bytes[0x5] << 8) | gpx->frame_bytes[0x4];

        if      (ADC_RT > 8191) { scT = 2; ADC_RT -= 8192; }
        else if (ADC_RT > 4095) { scT = 1; ADC_RT -= 4096; }
        else                    { scT = 0; } // also if (ADC_RT>>12)&3 == 3
    }
    else
    {
        scT     =  gpx->frame_bytes[0x3E]; // adr_0455h
        ADC_RT  = (gpx->frame_bytes[0x40] << 8) | gpx->frame_bytes[0x3F];
        ADC_RT -= 0xA000;
        //Tcal[0] = (gpx->frame_bytes[0x42] << 8) | gpx->frame_bytes[0x41];
        //Tcal[1] = (gpx->frame_bytes[0x44] << 8) | gpx->frame_bytes[0x43];
    }

    R = -1;
    // ADC12 , 4096 = 1<<12, max: 4095
    x = (4095.0-ADC_RT)/ADC_RT;  // (Vcc-Vout)/Vout = Vcc/Vout - 1
    if (scT < 3) {
        R =  Rs[scT] /( x - Rs[scT]/Rp[scT] );
    }

    if (R > 0)  T = 1.0/( p0 + p1*log(R) + p2*log(R)*log(R) + p3*log(R)*log(R)*log(R) );

    if (T-273.15 < -120.0 || T-273.15 > 60.0) T = 0; // T < -120C, T > 60C invalid

    return  T - 273.15; // Celsius
}

static float get_Tntc2(gpx_t *gpx) {
    // SMD ntc , RH-Temperature
    float Rs = 22.1e3;          // P5.6=Vcc
    float R25 = 2.2e3;// 0.119e3; //2.2e3;
    float b = 3650.0;           // B/Kelvin
    float T25 = 25.0 + 273.15;  // T0=25C, R0=R25=5k
    // -> Steinhart-Hart coefficients (polyfit):
    float p0 =  4.42606809e-03,
          p1 = -6.58184309e-04,
          p2 =  8.95735557e-05,
          p3 = -2.84347503e-06;
    float T = 0.0;              // T/Kelvin
    ui16_t ADC_ntc;             // M10: ADC12 P6.4(A4)
    float x, R;

    if (gpx->type == t_M20)
    {
        ADC_ntc  = (gpx->frame_bytes[0x07] << 8) | gpx->frame_bytes[0x06]; // M10: 0x40,0x3F
        x = (4095.0 - ADC_ntc)/ADC_ntc;  // (Vcc-Vout)/Vout
        R = Rs / x;
        if (R > 0)  T = 1.0/(1.0/T25 + 1.0/b * log(R/R25));
        //if (R > 0)  T =  1/( p0 + p1*log(R) + p2*log(R)*log(R) + p3*log(R)*log(R)*log(R) );
    }
    else
    {
        ADC_ntc  = (gpx->frame_bytes[0x5A] << 8) | gpx->frame_bytes[0x59];
        x = (4095.0 - ADC_ntc)/ADC_ntc;  // (Vcc-Vout)/Vout
        R = Rs / x;
        //if (R > 0)  T = 1/(1/T25 + 1/b * log(R/R25));
        if (R > 0)  T =  1/( p0 + p1*log(R) + p2*log(R)*log(R) + p3*log(R)*log(R)*log(R) );
    }

    return T - 273.15;
}

static float get_intTemp_m10(gpx_t *gpx) {
// on-chip temperature
    ui16_t ADC_Ti_raw = (gpx->frame_bytes[0x49] << 8) | gpx->frame_bytes[0x48]; // int.temp.diode, ref: 4095->1.5V
    float vti, ti;
    // INCH1A (temp.diode), slau144
    vti = ADC_Ti_raw/4095.0f * 1.5f; // V_REF+ = 1.5V, no calibration
    ti = (vti-0.986f)/0.00355f;      // 0.986/0.00355=277.75, 1.5/4095/0.00355=0.1032
    return ti;
    // SegmentA-Calibration:
    //ui16_t T30 = adr_10e2h; // CAL_ADC_15T30
    //ui16_t T85 = adr_10e4h; // CAL_ADC_15T85
    //float  tic = (ADC_Ti_raw-T30)*(85.0-30.0)/(T85-T30) + 30.0;
}
// M10
// Humidity Sensor
// U.P.S.I.
//
#define FREQ_CAPCLK (8e6/2)      // 8 MHz XT2 crystal, InputDivider IDx=01 (/2)
#define LN2         0.693147181
#define ADR_108A    1000.0       // 0x3E8=1000
//
static float get_count_55(gpx_t *gpx) { // CalRef 55%RH , T=20C ?
    ui32_t TBCREF_1000 = gpx->frame_bytes[0x32] | (gpx->frame_bytes[0x33]<<8) | (gpx->frame_bytes[0x34]<<16);
    return TBCREF_1000 / ADR_108A;
}
static float get_count_RH(gpx_t *gpx) {  // capture 1000 rising edges
    ui32_t TBCCR1_1000 = gpx->frame_bytes[0x35] | (gpx->frame_bytes[0x36]<<8) | (gpx->frame_bytes[0x37]<<16);
    return TBCCR1_1000 / ADR_108A;
}
static float get_TLC555freq(gpx_t *gpx) {
    return FREQ_CAPCLK / get_count_RH(gpx);
}
static float cRHc55_RH(gpx_t *gpx, float cRHc55) {  // C_RH / C_55
// U.P.S.I.
// C_RH/C_55 = 0.8955 + 0.002*RH , T=20C
// C_RH = C_RH(RH,T) , RH = RH(C_RH,T)
// C_RH/C_55 approx.eq. count_RH/count_ref
    float TH = get_Tntc2(gpx);
    float Tc = get_Temp(gpx);
    float rh = (cRHc55-0.8955)/0.002; // UPSI linear transfer function
    // temperature compensation
    float T0 = 0.0, T1 = -30.0; // T/C
    float T = Tc; // TH, TH-Tc (sensorT - T)
    if (T < T0) rh += T0 - T/5.5;        // approx/empirical
    if (T < T1) rh *= 1.0 + (T1-T)/75.0; // approx/empirical
    if (rh < 0.0) rh = 0.0;
    if (rh > 100.0) rh = 100.0;
    return rh;
}
static float get_55RH(gpx_t *gpx) {
    //ui32_t TBCREF_1000 = frame_bytes[0x32] | (frame_bytes[0x33]<<8) | (frame_bytes[0x34]<<16); // CalRef 55%RH , T=20C ?
    //ui32_t TBCCR1_1000 = frame_bytes[0x35] | (frame_bytes[0x36]<<8) | (frame_bytes[0x37]<<16); // FrqCnt TLC555
    //float  cRHc55 = TBCCR1_1000 / (float)TBCREF_1000; // CalRef 55%RH , T=20C ?
    float  cRHc55 = get_count_RH(gpx) / get_count_55(gpx); // CalRef 55%RH , T=20C ?
    return cRHc55_RH(gpx, cRHc55);
}
/*
static float get_C_RH() {  // TLC555 astable: R_A=3.65k, R_B=338k
    double R_B = 338e3;
    double R_A = 3.65e3;
    double C_RH = 1/get_TLC555freq() / (LN2 * (R_A + 2*R_B));
    return C_RH;
}
*/

// M20
static float get_m20RHraw(gpx_t *gpx) {
    float _rh = -1.0;
    float _RH = -1.0;
    ui16_t ADC_rh;

    ADC_rh = (gpx->frame_bytes[0x03] << 8) | gpx->frame_bytes[0x02];
    _rh = ADC_rh / (float)(1<<15);

    _RH = -1.0;
    if (_rh < 1.05) _RH = _rh*100.0;

    // Transfer function ?
    // Calibration ?
    // (Hyland and Wexler) Tntc2 (T_RH) <-> Tmain ?

    return _RH;
}

static float get_m20RH(gpx_t *gpx) {
// from DF9DQ,
// https://github.com/einergehtnochrein/ra-firmware
//
    float TU = get_Tntc2(gpx);
    float RH = -1.0f;
    float x;

    ui16_t humval = (gpx->frame_bytes[0x03] << 8) | gpx->frame_bytes[0x02];
    ui16_t rh_cal = (gpx->frame_bytes[0x30] << 8) | gpx->frame_bytes[0x2F];

    float humidityCalibration = 6.4e8f / (rh_cal + 80000.0f);

    x = (humval + 80000.0f) * humidityCalibration * (1.0f - 5.8e-4f * (TU-25.0f));
    x = 4.16e9f / x;
    x = 10.087f*x*x*x - 211.62f*x*x + 1388.2f*x - 2797.0f;

    RH = -1.0f;
    if (humval < 48000)
    {
        if (x > -20.0f && x < 120.f) {
            RH = x;
            if (RH < 0.0f  ) RH = 0.0f;
            if (RH > 100.0f) RH = 100.0f;
        }
    }

    // (Hyland and Wexler) Tntc2 (T_RH) <-> Tmain ?

    return RH;
}

static float get_P(gpx_t *gpx) {
//
    float hPa = 0.0f;

    if (gpx->type == t_M20)
    {
        ui32_t val = (gpx->frame_bytes[0x25] << 8) | gpx->frame_bytes[0x24]; // cf. DF9DQ
        ui8_t p0 = 0x00;

        if (gpx->fwVer >= 0x07) { // SPI1_P[0]
            p0 = gpx->frame_bytes[0x16];
        }
        val = (val << 8) | p0;

        if (val > 0) {
            hPa = val/(float)(16*256); // 4096=0x1000
        }
        if (hPa > 2560.0f) { // val > 0xA00000
            hPa = -1.0f;
        }
    }

    return hPa;
}

static float get_BatV(gpx_t *gpx) {
    float batV = 0.0f;

    if (gpx->type == t_M20)
    {
        ui8_t val = gpx->frame_bytes[0x26]; // cf. DF9DQ
        batV = val * (3.3f/255); // upper 8 bits ADC
    }
    else
    {
        ui32_t batADC = 0;
        // ADC12_A5/4, V_R+=2.5V : 4096/4
        // 0..1023 <-> 0V .. 2.5V
        batADC = (gpx->frame_bytes[0x46] << 8) | gpx->frame_bytes[0x45];
        // R1=[06D]=113kOhm
        // R2=[30D]=200kOhm
        // f=(R1+R2)/R2=2.77

        //batV = 6.62*batADC/1000.0;
        batV = 2.709 * batADC*2.5/1023.0;
    }

    return batV;
}


/* -------------------------------------------------------------------------- */

static int print_pos(gpx_t *gpx, int len, int bcOK, int csOK) {
    int err, err2;
    int pos_CNT = (gpx->type == t_M20) ? pos_m20CNT : pos_m10CNT;
    int pos_SN = (gpx->type == t_M20) ? pos_m20SN : pos_m10SN;

    err = 0; err2 = 0;
    if (gpx->type != t_M10plus && len > 0x24)
    {
        err |= get_GPStime(gpx); // incl. get_GPSweek(gpx)
        err |= get_GPSpos(gpx);
        err2 = get_GPSvel(gpx);
        Gps2Date(gpx->week, gpx->gpssec, &gpx->jahr, &gpx->monat, &gpx->tag);
    }
    else if (gpx->type == t_M10plus && len > 0x24) {
        err |= get_gtopGPStime(gpx);
        err |= get_gtopGPSdate(gpx);
        err |= get_gtopGPSpos(gpx);
        err2 = get_gtopGPSvel(gpx);
    }
    else err = 0xFF;

    if (!err) {

        (gpx->type == t_M20) ? get_m20SN(gpx) : get_m10SN(gpx);

        if (gpx->option.ptu && csOK) {
            gpx->T  = get_Temp(gpx);   // temperature
            gpx->TH = get_Tntc2(gpx);  // rel. humidity sensor temperature
            gpx->RH = (gpx->type == t_M20) ? get_m20RH(gpx) : get_55RH(gpx);     // relative humidity
            gpx->P  = get_P(gpx);      // (optional) pressure (M20)
        }

        gpx->batV = get_BatV(gpx);     // battery V

        if ( !gpx->option.slt )
        {
            fprintf(stdout, "%s", COLOPT(col_TXT));

            if (gpx->option.vbs >= 3) {
                fprintf(stdout, "[%3d] ", gpx->frame_bytes[pos_CNT]);
            }
            if (gpx->type != t_M10plus) {
                if (gpx->option.vbs >= 3) {
                    fprintf(stdout, "(W %s%d%s) ", COLOPT(col_GPSweek), gpx->week, COLOPT(col_TXT));
                }
                fprintf(stdout, "%s%s%s ", COLOPT(col_GPSTOW), weekday[gpx->wday], COLOPT(col_TXT));
            }
            fprintf(stdout, "%s%04d-%02d-%02d%s %s%02d:%02d:%06.3f%s ",
                    COLOPT(col_GPSdate), gpx->jahr, gpx->monat, gpx->tag, COLOPT(col_TXT),
                    COLOPT(col_GPSTOW), gpx->std, gpx->min, gpx->sek, COLOPT(col_TXT));
            fprintf(stdout, " lat: %s%.5f%s ", COLOPT(col_GPSlat), gpx->lat, COLOPT(col_TXT));
            fprintf(stdout, " lon: %s%.5f%s ", COLOPT(col_GPSlon), gpx->lon, COLOPT(col_TXT));
            fprintf(stdout, " alt: %s%.2f%s ", COLOPT(col_GPSalt), gpx->alt, COLOPT(col_TXT));
            if (!err2) {
                fprintf(stdout, "  vH: %s%4.1f%s  D: %s%5.1f%s  vV: %s%3.1f%s ",
                        COLOPT(col_GPSvel), gpx->vH, COLOPT(col_TXT),
                        COLOPT(col_GPSvel), gpx->vD, COLOPT(col_TXT),
                        COLOPT(col_GPSvel), gpx->vV, COLOPT(col_TXT));
            }
            if (gpx->option.vbs >= 1 && (bcOK || csOK)) { // SN
                fprintf(stdout, "  SN");
                if (gpx->option.vbs >= 3) fprintf(stdout, "[%02X]", gpx->type);
                fprintf(stdout, ": ");
                if (gpx->option.vbs >= 2) fprintf(stdout, "%s-", (gpx->type==t_M20) ? "M20" : "M10");
                fprintf(stdout, "%s%s%s", COLOPT(col_SN), gpx->SN, COLOPT(col_TXT));
            }
            if (gpx->option.vbs >= 1) {
                fprintf(stdout, "  # ");
                if (gpx->type == t_M20 && gpx->fwVer < 0x07) {
                    if      (bcOK > 0) fprintf(stdout, " %s(ok)%s", COLOPT(col_CSok), COLOPT(col_TXT));
                    else if (bcOK < 0) fprintf(stdout, " %s(oo)%s", COLOPT(col_CSoo), COLOPT(col_TXT));
                    else               fprintf(stdout, " %s(no)%s", COLOPT(col_CSno), COLOPT(col_TXT));
                }
                if (csOK) fprintf(stdout, " %s[OK]%s", COLOPT(col_CSok), COLOPT(col_TXT));
                else      fprintf(stdout, " %s[NO]%s", COLOPT(col_CSno), COLOPT(col_TXT));
            }
            if (gpx->option.ptu && csOK) {
                fprintf(stdout, " ");
                if (gpx->T > -273.0f)  fprintf(stdout, " T:%.1fC", gpx->T);
                if (gpx->RH > -0.5f)   fprintf(stdout, " RH=%.0f%%", gpx->RH);
                if (gpx->option.vbs >= 2) {
                    if (gpx->TH > -273.0f) fprintf(stdout, " TH:%.1fC", gpx->TH);
                }
                if (gpx->P > 0.0f) {
                    if      (gpx->P <  10.0f) fprintf(stdout, " P=%.3fhPa ", gpx->P);
                    else if (gpx->P < 100.0f) fprintf(stdout, " P=%.2fhPa ", gpx->P);
                    else                      fprintf(stdout, " P=%.1fhPa ", gpx->P);
                }
                if (gpx->type != t_M20 && gpx->option.vbs >= 3) {
                    float fq555 = get_TLC555freq(gpx);
                    gpx->Ti = get_intTemp_m10(gpx);
                    fprintf(stdout, "  (Ti:%.1fC)", gpx->Ti);
                    fprintf(stdout, " (%.3fkHz)", fq555/1e3);
                }
            }
            if (gpx->option.vbs >= 3 && csOK) {
                fprintf(stdout, " (bat:%.2fV)", gpx->batV);
            }
            fprintf(stdout, "%s", COLOPT(ANSI_COLOR_RESET));

            fprintf(stdout, "\n");
        }


        if (gpx->option.jsn) {
            // Print out telemetry data as JSON
            if (csOK)
            {
                char *ver_jsn = NULL;

                if (gpx->type == t_M20)
                {
                    char sn_id[4+12+4] = "M20-";

                    strncpy(sn_id+4, gpx->SN, 12+4);
                    sn_id[15+4] = '\0';

                    fprintf(stdout, "{ \"type\": \"%s\"", "M20");
                    fprintf(stdout, ", \"frame\": %lu, ", (unsigned long)gpx->gps_cnt); // sec_gps0+0.5
                    fprintf(stdout, "\"id\": \"%s\", \"datetime\": \"%04d-%02d-%02dT%02d:%02d:%06.3fZ\", \"lat\": %.5f, \"lon\": %.5f, \"alt\": %.5f, \"vel_h\": %.5f, \"heading\": %.5f, \"vel_v\": %.5f",
                                sn_id, gpx->jahr, gpx->monat, gpx->tag, gpx->std, gpx->min, gpx->sek, gpx->lat, gpx->lon, gpx->alt, gpx->vH, gpx->vD, gpx->vV);
                    if (gpx->option.ptu) { // temperature
                        if (gpx->T > -273.0f) fprintf(stdout, ", \"temp\": %.1f", gpx->T );
                        if (gpx->RH > -0.5f)  fprintf(stdout, ", \"humidity\": %.1f", gpx->RH );
                        if (gpx->P > 0.0f)    fprintf(stdout, ", \"pressure\": %.2f",  gpx->P );
                    }
                    fprintf(stdout, ", \"batt\": %.2f", gpx->batV);
                    fprintf(stdout, ", \"rawid\": \"M20_%02X%02X%02X\"", gpx->frame_bytes[pos_SN], gpx->frame_bytes[pos_SN+1], gpx->frame_bytes[pos_SN+2]); // gpx->type
                    fprintf(stdout, ", \"subtype\": \"0x%02X\"", gpx->type);
                    if (gpx->jsn_freq > 0) {
                        fprintf(stdout, ", \"freq\": %d", gpx->jsn_freq);
                    }

                    // Reference time/position
                    fprintf(stdout, ", \"ref_datetime\": \"%s\"", "GPS" ); // {"GPS", "UTC"} GPS-UTC=leap_sec
                    fprintf(stdout, ", \"ref_position\": \"%s\"", "GPS" ); // {"GPS", "MSL"} GPS=ellipsoid , MSL=geoid
                }
                else // M10
                {   // since M10 GPS time was converted in UTC before (if leap seconds in data)
                    int j;
                    char sn_id[4+12] = "M10-";
                    ui8_t aprs_id[4];
                    double sec_gps0 = (double)gpx->week*SECONDS_IN_WEEK + gpx->tow_ms/1e3;
                    // UTC = GPS - UTC_OFS  (ab 1.1.2017: UTC_OFS=18sec)
                    int utc_s = gpx->gpssec - gpx->utc_ofs;
                    int utc_week = gpx->week;
                    int utc_jahr; int utc_monat; int utc_tag;
                    int utc_std; int utc_min; float utc_sek;
                    if (utc_s < 0) {
                        utc_week -= 1;
                        utc_s += 604800; // 604800sec = 1week
                    }
                    if (gpx->type == t_M10) {
                        Gps2Date(utc_week, utc_s, &utc_jahr, &utc_monat, &utc_tag);
                        utc_s  %= (24*3600); // 86400sec = 1day
                        utc_std =  utc_s/3600;
                        utc_min = (utc_s%3600)/60;
                        utc_sek =  utc_s%60 + (gpx->tow_ms % 1000)/1000.0;
                    }
                    else {
                        utc_jahr  = gpx->jahr;
                        utc_monat = gpx->monat;
                        utc_tag   = gpx->tag;
                        utc_std = gpx->std;
                        utc_min = gpx->min;
                        utc_sek = gpx->sek;
                    }

                    strncpy(sn_id+4, gpx->SN, 12);
                    sn_id[15] = '\0';
                    for (j = 0; sn_id[j]; j++) { if (sn_id[j] == ' ') sn_id[j] = '-'; }

                    fprintf(stdout, "{ \"type\": \"%s\"", "M10");
                    fprintf(stdout, ", \"frame\": %lu, ", (unsigned long)(sec_gps0+0.5));
                    fprintf(stdout, "\"id\": \"%s\", \"datetime\": \"%04d-%02d-%02dT%02d:%02d:%06.3fZ\", \"lat\": %.5f, \"lon\": %.5f, \"alt\": %.5f, \"vel_h\": %.5f, \"heading\": %.5f, \"vel_v\": %.5f",
                                sn_id, utc_jahr, utc_monat, utc_tag, utc_std, utc_min, utc_sek, gpx->lat, gpx->lon, gpx->alt, gpx->vH, gpx->vD, gpx->vV);
                    if (gpx->type == t_M10) {
                        fprintf(stdout, ", \"sats\": %d", gpx->numSV);
                    }
                    // APRS id, 9 characters
                    aprs_id[0] = gpx->frame_bytes[pos_SN+2];
                    aprs_id[1] = gpx->frame_bytes[pos_SN] & 0xF;
                    aprs_id[2] = gpx->frame_bytes[pos_SN+4];
                    aprs_id[3] = gpx->frame_bytes[pos_SN+3];
                    fprintf(stdout, ", \"aprsid\": \"ME%02X%1X%02X%02X\"", aprs_id[0], aprs_id[1], aprs_id[2], aprs_id[3]);
                    fprintf(stdout, ", \"batt\": %.2f", gpx->batV);
                    // temperature (and humidity)
                    if (gpx->option.ptu) {
                        if (gpx->T > -273.0) fprintf(stdout, ", \"temp\": %.1f", gpx->T);
                        if (gpx->option.vbs >= 2) {
                            if (gpx->RH > -0.5) fprintf(stdout, ", \"humidity\": %.1f", gpx->RH);
                        }
                    }
                    fprintf(stdout, ", \"rawid\": \"M10_%02X%02X%02X%02X%02X\"", gpx->frame_bytes[pos_SN], gpx->frame_bytes[pos_SN+1],
                                                gpx->frame_bytes[pos_SN+2], gpx->frame_bytes[pos_SN+3], gpx->frame_bytes[pos_SN+4]); // gpx->type
                    fprintf(stdout, ", \"subtype\": \"0x%02X\"", gpx->type);
                    if (gpx->jsn_freq > 0) {
                        fprintf(stdout, ", \"freq\": %d", gpx->jsn_freq);
                    }

                    // Reference time/position       (M10 time ref UTC only for json)
                    fprintf(stdout, ", \"ref_datetime\": \"%s\"", "UTC" ); // {"GPS", "UTC"} GPS-UTC=leap_sec
                    fprintf(stdout, ", \"ref_position\": \"%s\"", "GPS" ); // {"GPS", "MSL"} GPS=ellipsoid , MSL=geoid
                    fprintf(stdout, ", \"gpsutc_leapsec\": %d", gpx->utc_ofs); // GPS-UTC offset, utc_s = gpx->gpssec - gpx->utc_ofs;
                }
                #ifdef VER_JSN_STR
                    ver_jsn = VER_JSN_STR;
                #endif
                if (ver_jsn && *ver_jsn != '\0') fprintf(stdout, ", \"version\": \"%s\"", ver_jsn);

                // raw frame
                if (gpx->option.jsn & 2) {
                    int _j;
                    fprintf(stdout, ", \"rawfrm\": \"");
                    for (_j = 0; _j < len+1; _j++) {
                        fprintf(stdout, "%02x", gpx->frame_bytes[_j]);
                    }
                    fprintf(stdout, "\"");
                }

                fprintf(stdout, " }\n");
                fprintf(stdout, "\n");
            }
        }

    }

    return err;
}

static int print_frame(gpx_t *gpx, int pos, int b2B) {
    int ret = 0;
    int i;
    ui8_t byte;
    int cs1=0, cs2=0;
    int bc1=0, bc2=0, bc=0;
    int stdFLEN = m20stdFLEN; // M10:stdFLEN=0x64,auxFLEN=0x76; M20:stdFLEN=0x45,auxFLEN=0x6F ?
    int flen = m20stdFLEN;
    int pos_fw = pos_m20stdFW;
    int pos_check = pos_m20stdCheck;

    if (b2B) {
        bits2bytes(gpx->frame_bits, gpx->frame_bytes);
    }

    switch (gpx->frame_bytes[1]) {
        case 0x8F: gpx->type = t_M2K2;    break;
        case 0x9F: gpx->type = t_M10;     break;
        case 0x49: gpx->type = t_M10dub;  break; // double frame
        case 0xAF: gpx->type = t_M10plus; break;
        case 0x20: gpx->type = t_M20;     break;
        default  : gpx->type = t_M10; // colors...
    }

    if (gpx->type != t_M20) {
        stdFLEN = m10stdFLEN;
        flen = m10stdFLEN; // M10:stdFLEN=0x64,auxFLEN=0x76; M20:stdFLEN=0x45,auxFLEN=0x6F ?
        //pos_fw;
        pos_check = pos_m10Check;
    }

    flen = gpx->frame_bytes[0];
    if (flen == 0x00) {
        return 0;
    }
    if (pos < flen*8) flen = pos/8;

    if (flen == stdFLEN) gpx->auxlen = 0;
    else {
        gpx->auxlen = flen - stdFLEN;
        //if (gpx->auxlen < 0 || gpx->auxlen > AUX_LEN) gpx->auxlen = 0; // 0x43,0x45
        if (gpx->auxlen < 0) {
            gpx->auxlen = 0;
            pos_fw = flen-2; // only if flen < stdFLEN
        }
        else if (gpx->auxlen > AUX_LEN) {
            gpx->auxlen = AUX_LEN;
            flen = stdFLEN+AUX_LEN;
        }
    }
    pos_check = flen-1;

    cs1 = (gpx->frame_bytes[pos_check] << 8) | gpx->frame_bytes[pos_check+1];
    cs2 = checkM10(gpx->frame_bytes, pos_check);
    gpx->frm_ok = (cs1 == cs2);

    if (cs1 != cs2) {
        int j, h = 0;   // 9F, AF: M10(+) , 49: M10dub
        int _t20=0;     // 20: M20
        for (j = 0; j < 4; j++) { h += (gpx->type>>j) & 1; } // 0x9F & 0x0F  (bit0..3)
        if (h < 2 || h == 2 && (gpx->type & 0xF0) == 0x20) { _t20 = 1; }
        if (_t20) {
            if (gpx->m10bd9616 == 0) { ret = BAUD_M20; } // 45 20: 9600 baud
        }
        else {
            ret = gpx->m10bd9616 ? BAUD_M10  // 64 9F/AF: 9616 baud  (M10dub 64 49)
                                 : BAUD_M20; // 66 9F   : 9600 baud  (2025)
        }
    }

    if (gpx->type == t_M20) {
        gpx->fwVer = gpx->frame_bytes[pos_fw];
        if (gpx->fwVer > 0x20) gpx->fwVer = 0;

        bc1 = (gpx->frame_bytes[pos_m20BlkChk] << 8) | gpx->frame_bytes[pos_m20BlkChk+1];
        bc2 = blk_checkM10(len_BlkChk, gpx->frame_bytes+2); // len(essentialBlock+chk16) = 0x16
        if (bc1 == bc2)    bc = 1;
        else if (bc1 == 0) bc = -1;
        else               bc = 0;
    }

    if (gpx->option.raw) {

        if (1 /*&& gpx->frame_bytes[1] != 0x49 */) {
            fprintf(stdout, "%s", COLOPT(col_FRTXT));
            for (i = 0; i < flen+1; i++)
            {
                byte = gpx->frame_bytes[i];
                if  (i == 1) fprintf(stdout, "%s", COLOPT(col_Mtype));

                if (gpx->type == t_M20)
                {
                    if ((i >= pos_m20GPSTOW)   &&  (i < pos_m20GPSTOW+3))   fprintf(stdout, "%s", COLOPT(col_GPSTOW));
                    if ((i >= pos_m20GPSlat)   &&  (i < pos_m20GPSlat+4))   fprintf(stdout, "%s", COLOPT(col_GPSlat));
                    if ((i >= pos_m20GPSlon)   &&  (i < pos_m20GPSlon+4))   fprintf(stdout, "%s", COLOPT(col_GPSlon));
                    if ((i >= pos_m20GPSalt)   &&  (i < pos_m20GPSalt+3))   fprintf(stdout, "%s", COLOPT(col_GPSalt));
                    if ((i >= pos_m20GPSweek)  &&  (i < pos_m20GPSweek+2))  fprintf(stdout, "%s", COLOPT(col_GPSweek));
                    if ((i >= pos_m20GPSvE)    &&  (i < pos_m20GPSvE+2))    fprintf(stdout, "%s", COLOPT(col_GPSvel));
                    if ((i >= pos_m20GPSvN)    &&  (i < pos_m20GPSvN+2))    fprintf(stdout, "%s", COLOPT(col_GPSvel));
                    if ((i >= pos_m20GPSvU)    &&  (i < pos_m20GPSvU+2))    fprintf(stdout, "%s", COLOPT(col_GPSvel));
                    if ((i >= pos_m20SN)       &&  (i < pos_m20SN+3))       fprintf(stdout, "%s", COLOPT(col_SN));
                    if  (i == pos_m20CNT)                                   fprintf(stdout, "%s", COLOPT(col_CNT));
                    if (gpx->fwVer < 0x07) {
                        if ((i >= pos_m20BlkChk)   &&  (i < pos_m20BlkChk+2))   fprintf(stdout, "%s", COLOPT(col_Check));
                    } else {
                        if ((i >= pos_m20BlkChk+1) &&  (i < pos_m20BlkChk+2))   fprintf(stdout, "%s", COLOPT(col_Check));
                    }
                    if (i >= 0x02 && i <= 0x03)  fprintf(stdout, "%s", COLOPT(col_ptuU));
                    if (i >= 0x04 && i <= 0x05)  fprintf(stdout, "%s", COLOPT(col_ptuT));
                    if (i >= 0x06 && i <= 0x07)  fprintf(stdout, "%s", COLOPT(col_ptuTH));
                    if (i == 0x16 && gpx->fwVer >= 0x07 || i >= 0x24 && i <= 0x25)  fprintf(stdout, "%s", COLOPT(col_ptuP));
                }
                else if (gpx->type == t_M10)
                {
                    if ((i >= pos_m10GPSTOW)   &&  (i < pos_m10GPSTOW+4))   fprintf(stdout, "%s", COLOPT(col_GPSTOW));
                    if ((i >= pos_m10GPSlat)   &&  (i < pos_m10GPSlat+4))   fprintf(stdout, "%s", COLOPT(col_GPSlat));
                    if ((i >= pos_m10GPSlon)   &&  (i < pos_m10GPSlon+4))   fprintf(stdout, "%s", COLOPT(col_GPSlon));
                    if ((i >= pos_m10GPSalt)   &&  (i < pos_m10GPSalt+4))   fprintf(stdout, "%s", COLOPT(col_GPSalt));
                    if ((i >= pos_m10GPSweek)  &&  (i < pos_m10GPSweek+2))  fprintf(stdout, "%s", COLOPT(col_GPSweek));
                    if ((i >= pos_m10GPSvE)    &&  (i < pos_m10GPSvE+6))    fprintf(stdout, "%s", COLOPT(col_GPSvel));
                    if ((i >= pos_m10SN) && (i < pos_m10SN+5)) fprintf(stdout, "%s", COLOPT(col_SN));
                    if ((i == pos_m10CNT)) fprintf(stdout, "%s", COLOPT(col_CNT));
                }
                else if (gpx->type == t_M10plus)
                {
                    if ((i >= pos_gtopGPSlat)   &&  (i < pos_gtopGPSlat+4))   fprintf(stdout, "%s", COLOPT(col_GPSlat));
                    if ((i >= pos_gtopGPSlon)   &&  (i < pos_gtopGPSlon+4))   fprintf(stdout, "%s", COLOPT(col_GPSlon));
                    if ((i >= pos_gtopGPSalt)   &&  (i < pos_gtopGPSalt+3))   fprintf(stdout, "%s", COLOPT(col_GPSalt));
                    if ((i >= pos_gtopGPSvE)    &&  (i < pos_gtopGPSvE+6))    fprintf(stdout, "%s", COLOPT(col_GPSvel));
                    if ((i >= pos_gtopGPStime)  &&  (i < pos_gtopGPStime+3))  fprintf(stdout, "%s", COLOPT(col_GPSTOW));
                    if ((i >= pos_gtopGPSdate)  &&  (i < pos_gtopGPSdate+3))  fprintf(stdout, "%s", COLOPT(col_GPSweek));
                    if ((i >= pos_m10SN) && (i < pos_m10SN+5)) fprintf(stdout, "%s", COLOPT(col_SN));
                    if ((i == pos_m10CNT)) fprintf(stdout, "%s", COLOPT(col_CNT));
                }

                if ((i >= pos_check)  &&  (i < pos_check+2))  fprintf(stdout, "%s", COLOPT(col_Check));
                fprintf(stdout, "%02x", byte);
                fprintf(stdout, "%s", COLOPT(col_FRTXT));
            }
            if (gpx->option.vbs) {
                fprintf(stdout, " # %s%04x%s", COLOPT(col_Check), cs2, COLOPT(col_FRTXT));
                if (gpx->type == t_M20 && gpx->fwVer < 0x07) {
                    if      (bc > 0) fprintf(stdout, " %s(ok)%s", COLOPT(col_CSok), COLOPT(col_TXT));
                    else if (bc < 0) fprintf(stdout, " %s(oo)%s", COLOPT(col_CSoo), COLOPT(col_TXT));
                    else             fprintf(stdout, " %s(no)%s", COLOPT(col_CSno), COLOPT(col_TXT));
                }
                if (cs1 == cs2) fprintf(stdout, " %s[OK]%s", COLOPT(col_CSok), COLOPT(col_TXT));
                else            fprintf(stdout, " %s[NO]%s", COLOPT(col_CSno), COLOPT(col_TXT));
            }
            fprintf(stdout, "%s\n", COLOPT(ANSI_COLOR_RESET));
        }
        else {
            for (i = 0; i < flen+1; i++) {
                byte = gpx->frame_bytes[i];
                fprintf(stdout, "%02x", byte);
            }
            if (gpx->option.vbs) {
                fprintf(stdout, " # %04x", cs2);
                if (gpx->type == t_M20 && gpx->fwVer < 0x07) {
                    if      (bc > 0) fprintf(stdout, " (ok)");
                    else if (bc < 0) fprintf(stdout, " (oo)");
                    else             fprintf(stdout, " (no)");
                }
                if (cs1 == cs2) fprintf(stdout, " [OK]"); else fprintf(stdout, " [NO]");
            }
            fprintf(stdout, "\n");
        }
        if (gpx->option.slt /*&& gpx->option.jsn*/ && gpx->type != t_M10dub) {
            print_pos(gpx, flen, bc, cs1 == cs2);
        }
    }
    else if (gpx->type == t_M10dub) {
        if (gpx->option.vbs == 3) {
            for (i = 0; i < FRAME_LEN+gpx->auxlen; i++) {
                byte = gpx->frame_bytes[i];
                fprintf(stdout, "%02x", byte);
            }
            if (cs1 == cs2) fprintf(stdout, " [OK]"); else fprintf(stdout, " [NO]");
            fprintf(stdout, "\n");
        }
    }
    else print_pos(gpx, flen, bc, cs1 == cs2);

    return ret;  //(gpx->frame_bytes[0]<<8)|gpx->frame_bytes[1]
}

/* -------------------------------------------------------------------------- */

#define m10GPSweekbit14 (pos_m10GPSweek*8+1)

static int M10bd9616(dsp_t *dsp, int bit) {
    // GPS-week < 4096: bit14=0
    // (pos_m10GPSweek*8+1)*2*spsM10
    // 514*spsM10: s0==s1
    // 514*spsM20: s0!=s1
    // M10gtop: pos_m10GPSweek <-> pos_m10gtopGPS_SATstatus ?
    double sps9616 = dsp->DFT.sr/(double)BAUD_M10;
    int sympos = m10GPSweekbit14*2*sps9616 + 0.5;
    int __pos = dsp->mv_pos + sympos + 1;
    int _pp = 4;
    for (_pp = -2; _pp < 3; _pp++) {
        if (dsp->bufs[(__pos+_pp-1 + dsp->M) % dsp->M] * dsp->bufs[(__pos+_pp + dsp->M) % dsp->M] < 0) break;
    }
    return (_pp >= 3);
}


int main(int argc, char **argv) {

    //int option_res = 0;      // genauere Bitmessung
    int option_min = 0;
    int option_iq = 0;
    int option_iqdc = 0;
    int option_lp = 0;
    int option_dc = 0;
    int option_noLUT = 0;
    int option_softin = 0;
    int option_pcmraw = 0;
    int wavloaded = 0;
    int sel_wavch = 0;     // audio channel: left
    int spike = 0;
    int rawhex = 0;
    int cfreq = -1;

    float baudrate = -1;

    FILE *fp = NULL;
    char *fpname = NULL;

    int mbd = 0;
    int br_difs = 1; // first diff: don't wait

    int k;

    int bit, bit0;
    int bitpos = 0;
    int bitQ;
    int pos;
    hsbit_t hsbit, hsbit1;

    //int headerlen = 0;

    int header_found = 0;

    float thres = 0.76;
    float _mv = 0.0;

    float lpIQ_bw = 24e3;

    int symlen = 2;
    int bitofs = 0; // 0 .. +2
    int shift = 0;

    pcm_t pcm = {0};
    dsp_t dsp = {0};  //memset(&dsp, 0, sizeof(dsp));

    hdb_t hdb = {0};

    gpx_t gpx = {0};


#ifdef CYGWIN
    _setmode(fileno(stdin), _O_BINARY);  // _setmode(_fileno(stdin), _O_BINARY);
#endif
    setbuf(stdout, NULL);


    fpname = argv[0];
    ++argv;
    while ((*argv) && (!wavloaded)) {
        if      ( (strcmp(*argv, "-h") == 0) || (strcmp(*argv, "--help") == 0) ) {
            fprintf(stderr, "%s [options] audio.wav\n", fpname);
            fprintf(stderr, "  options:\n");
            //fprintf(stderr, "       -v, --verbose\n");
            fprintf(stderr, "       -r, --raw\n");
            fprintf(stderr, "       -c, --color\n");
            return 0;
        }
        else if ( (strcmp(*argv, "-v") == 0) || (strcmp(*argv, "--verbose") == 0) ) {
            gpx.option.vbs = 1;
        }
        else if ( (strcmp(*argv, "-vv" ) == 0) ) gpx.option.vbs = 2;
        else if ( (strcmp(*argv, "-vvv") == 0) ) gpx.option.vbs = 3;
        else if ( (strcmp(*argv, "-r") == 0) || (strcmp(*argv, "--raw") == 0) ) {
            gpx.option.raw = 1;
        }
        else if ( (strcmp(*argv, "-i") == 0) || (strcmp(*argv, "--invert") == 0) ) {
            gpx.option.inv = 1;  // nicht noetig
        }
        else if ( (strcmp(*argv, "-c") == 0) || (strcmp(*argv, "--color") == 0) ) {
            gpx.option.col = 1;
        }
        else if ( (strcmp(*argv, "--br") == 0) ) {
            ++argv;
            if (*argv) {
                baudrate = atof(*argv);
                if (baudrate < 9000 || baudrate > 10000) baudrate = BAUD_M20; // default: M20:9600, M10:9615
            }
            else return -1;
        }
        //else if   (strcmp(*argv, "--res") == 0) { option_res = 1; }
        else if ( (strcmp(*argv, "--ptu") == 0) ) {
            gpx.option.ptu = 1;
        }
        else if ( (strcmp(*argv, "--spike") == 0) ) {
            spike = 1;
        }
        else if   (strcmp(*argv, "--ch2") == 0) { sel_wavch = 1; }  // right channel (default: 0=left)
        else if   (strcmp(*argv, "--softin") == 0)  { option_softin = 1; }  // float32 soft input
        else if   (strcmp(*argv, "--softinv") == 0) { option_softin = 2; }  // float32 inverted soft input
        else if   (strcmp(*argv, "--silent") == 0) { gpx.option.slt = 1; }
        else if   (strcmp(*argv, "--ths") == 0) {
            ++argv;
            if (*argv) {
                thres = atof(*argv);
            }
            else return -1;
        }
        else if ( (strcmp(*argv, "-d") == 0) ) {
            ++argv;
            if (*argv) {
                shift = atoi(*argv);
                if (shift >  4) shift =  4;
                if (shift < -4) shift = -4;
            }
            else return -1;
        }
        else if   (strcmp(*argv, "--iq0") == 0) { option_iq = 1; }  // differential/FM-demod
        else if   (strcmp(*argv, "--iq2") == 0) { option_iq = 2; }
        else if   (strcmp(*argv, "--iq3") == 0) { option_iq = 3; }  // iq2==iq3
        else if   (strcmp(*argv, "--iqdc") == 0) { option_iqdc = 1; }  // iq-dc removal (iq0,2,3)
        else if   (strcmp(*argv, "--IQ") == 0) { // fq baseband -> IF (rotate from and decimate)
            double fq = 0.0;                     // --IQ <fq> , -0.5 < fq < 0.5
            ++argv;
            if (*argv) fq = atof(*argv);
            else return -1;
            if (fq < -0.5) fq = -0.5;
            if (fq >  0.5) fq =  0.5;
            dsp.xlt_fq = -fq; // S(t) -> S(t)*exp(-f*2pi*I*t)
            option_iq = 5;
        }
        else if   (strcmp(*argv, "--lpIQ") == 0) { option_lp |= LP_IQ; }  // IQ/IF lowpass
        else if   (strcmp(*argv, "--lpbw") == 0) {  // IQ lowpass BW / kHz
            double bw = 0.0;
            ++argv;
            if (*argv) bw = atof(*argv);
            else return -1;
            if (bw > 4.6 && bw < 48.0) lpIQ_bw = bw*1e3;
            option_lp |= LP_IQ;
        }
        else if   (strcmp(*argv, "--lpFM") == 0) { option_lp |= LP_FM; }  // FM lowpass
        else if   (strcmp(*argv, "--dc") == 0) { option_dc = 1; }
        else if   (strcmp(*argv, "--noLUT") == 0) { option_noLUT = 1; }
        else if   (strcmp(*argv, "--min") == 0) {
            option_min = 1;
        }
        else if   (strcmp(*argv, "--json") == 0) { gpx.option.jsn |= 1; }
        else if   (strcmp(*argv, "--jsn_cfq") == 0) {
            int frq = -1;  // center frequency / Hz
            ++argv;
            if (*argv) frq = atoi(*argv); else return -1;
            if (frq < 300000000) frq = -1;
            cfreq = frq;
        }
        else if (strcmp(*argv, "--json_raw") == 0) { gpx.option.jsn |= 2; }
        else if (strcmp(*argv, "--rawhex") == 0) { rawhex = 2; }  // raw hex input
        else if (strcmp(*argv, "-") == 0) {
            int sample_rate = 0, bits_sample = 0, channels = 0;
            ++argv;
            if (*argv) sample_rate = atoi(*argv); else return -1;
            ++argv;
            if (*argv) bits_sample = atoi(*argv); else return -1;
            channels = 2;
            if (sample_rate < 1 || (bits_sample != 8 && bits_sample != 16 && bits_sample != 32)) {
                fprintf(stderr, "- <sr> <bs>\n");
                return -1;
            }
            pcm.sr  = sample_rate;
            pcm.bps = bits_sample;
            pcm.nch = channels;
            option_pcmraw = 1;
        }
        else {
            fp = fopen(*argv, "rb");
            if (fp == NULL) {
                fprintf(stderr, "error: open %s\n", *argv);
                return -1;
            }
            wavloaded = 1;
        }
        ++argv;
    }
    if (!wavloaded) fp = stdin;

    if (option_iq == 5 && option_dc) option_lp |= LP_FM;

    // LUT faster for decM, however frequency correction after decimation
    // LUT recommonded if decM > 2
    //
    if (option_noLUT && option_iq == 5) dsp.opt_nolut = 1; else dsp.opt_nolut = 0;


    if (gpx.option.raw && gpx.option.jsn) gpx.option.slt = 1;

    if (cfreq > 0) gpx.jsn_freq = (cfreq+500)/1000;


    #ifdef EXT_FSK
    if (!option_softin) {
        option_softin = 1;
        fprintf(stderr, "reading float32 soft symbols\n");
    }
    #endif

    if (!rawhex) {
        if (!option_softin) {

            if (option_iq == 0 && option_pcmraw) {
                fclose(fp);
                fprintf(stderr, "error: raw data not IQ\n");
                return -1;
            }
            if (option_iq) sel_wavch = 0;

            pcm.sel_ch = sel_wavch;
            if (option_pcmraw == 0) {
                k = read_wav_header(&pcm, fp);
                if ( k < 0 ) {
                    fclose(fp);
                    fprintf(stderr, "error: wav header\n");
                    return -1;
                }
            }

            if (cfreq > 0) {
                int fq_kHz = (cfreq - dsp.xlt_fq*pcm.sr + 500)/1e3;
                gpx.jsn_freq = fq_kHz;
            }

            // m10: BT>1?, h=1.2 ?
            symlen = 2;

            // init dsp
            //
            dsp.fp = fp;
            dsp.sr = pcm.sr;
            dsp.bps = pcm.bps;
            dsp.nch = pcm.nch;
            dsp.ch = pcm.sel_ch;
            dsp.br = (float)BAUD_M20;
            dsp.sps = (float)dsp.sr/dsp.br;
            dsp.symlen = symlen;
            dsp.symhd = 1; // M10!header
            dsp._spb = dsp.sps*symlen;
            dsp.hdr = rawheader;
            dsp.hdrlen = strlen(rawheader);
            dsp.BT = 1.8; // bw/time (ISI) // 1.0..2.0  // M20 ?
            dsp.h = 0.9;  // 1.2 modulation index       // M20 ?
            dsp.opt_iq = option_iq;
            dsp.opt_iqdc = option_iqdc;
            dsp.opt_lp = option_lp;
            dsp.lpIQ_bw = lpIQ_bw; //24e3; // IF lowpass bandwidth
            dsp.lpFM_bw = 10e3; // FM audio lowpass
            dsp.opt_dc = option_dc;
            dsp.opt_IFmin = option_min;

            if ( dsp.sps < 8 ) {
                fprintf(stderr, "note: sample rate low (%.1f sps)\n", dsp.sps);
            }

            if (baudrate > 0) {
                dsp.br = (float)baudrate;
                dsp.sps = (float)dsp.sr/dsp.br;
                fprintf(stderr, "sps corr: %.4f\n", dsp.sps);
            }

            //headerlen = dsp.hdrlen;


            k = init_buffers(&dsp);
            if ( k < 0 ) {
                fprintf(stderr, "error: init buffers\n");
                return -1;
            }

            bitofs += shift;
        }
        else {
            // init circular header bit buffer
            hdb.hdr = rawheader;
            hdb.len = strlen(rawheader);
            //hdb.thb = 1.0 - 3.1/(float)hdb.len; // 1.0-max_bit_errors/hdrlen
            hdb.bufpos = -1;
            hdb.buf = NULL;
            /*
            calloc(hdb.len, sizeof(char));
            if (hdb.buf == NULL) {
                fprintf(stderr, "error: malloc\n");
                return -1;
            }
            */
            hdb.ths = 0.8; // caution 0.7: false positive / offset
            hdb.sbuf = calloc(hdb.len, sizeof(float));
            if (hdb.sbuf == NULL) {
                fprintf(stderr, "error: malloc\n");
                return -1;
            }
        }


        while ( 1 )
        {
            if (option_softin) {
                header_found = find_softbinhead(fp, &hdb, &_mv, option_softin == 2);
            }
            else {                                                              // FM-audio:
                header_found = find_header(&dsp, thres, 2, bitofs, dsp.opt_dc); // optional 2nd pass: dc=0
                _mv = dsp.mv;
            }

            if (header_found == EOF) break;

            // mv == correlation score
            if (_mv*(0.5-gpx.option.inv) < 0) {
                gpx.option.inv ^= 0x1;  // M10: irrelevant
            }

            if (header_found) {

                bitpos = 0;
                pos = 0;
                pos /= 2;
                bit0 = '0'; // oder: _mv[j] > 0

                while ( pos < BITFRAME_LEN+BITAUX_LEN ) {

                    if (option_softin) {
                        float s1 = 0.0;
                        float s2 = 0.0;
                        float s = 0.0;
                        bitQ = f32soft_read(fp, &s1, option_softin == 2);
                        if (bitQ != EOF) {
                            bitQ = f32soft_read(fp, &s2, option_softin == 2);
                            if (bitQ != EOF) {
                                s = s2-s1; // integrate both symbols  // only 2nd Manchester symbol: s2
                                bit = (s>=0.0); // no soft decoding
                            }
                        }
                    }
                    else {
                        float bl = -1;
                        if (option_iq >= 2) spike = 0;
                        if (option_iq > 2)  bl = 4.0;
                        //bitQ = read_slbit(&dsp, &bit, 0, bitofs, bitpos, bl, spike); // symlen=2
                        bitQ = read_softbit2p(&dsp, &hsbit, 0, bitofs, bitpos, bl, spike, &hsbit1); // symlen=2
                        bit = hsbit.hb;
                        if (pos == m10GPSweekbit14) {
                            gpx.m10bd9616 = M10bd9616(&dsp, m10GPSweekbit14);
                        }
                    }
                    if ( bitQ == EOF ) { break; }

                    gpx.frame_bits[pos] = 0x31 ^ (bit0 ^ bit);
                    pos++;
                    bit0 = bit;
                    bitpos += 1;
                }
                gpx.frame_bits[pos] = '\0';

                mbd = print_frame(&gpx, pos, 1);
                if (gpx.frm_ok) {
                    br_difs = 0;
                }
                else if (dsp.br != mbd) {
                    br_difs += 1;
                    if (br_difs > 1) {
                        br_difs = 0;
                        if (mbd == BAUD_M10) {
                            dsp.br = BAUD_M10;
                            dsp.sps = (float)dsp.sr/dsp.br;
                        }
                        else if (mbd == BAUD_M20) {
                            dsp.br = BAUD_M20;
                            dsp.sps = (float)dsp.sr/dsp.br;
                        }
                    }
                }

                if (pos < BITFRAME_LEN) break;

                header_found = 0;

                // bis Ende der Sekunde vorspulen; allerdings Doppel-Frame alle 10 sek
                // M20 only single frame ... AUX ?
                if (gpx.option.vbs < 3) { // && (regulare frame)
                    // -> no t_M10dub detection
                    while ( bitpos < 5*BITFRAME_LEN ) {
                        if (option_softin) {
                            float s = 0.0;
                            bitQ = f32soft_read(fp, &s, option_softin == 2);
                        }
                        else {
                            bitQ = read_slbit(&dsp, &bit, 0, bitofs, bitpos, -1, 0); // symlen=2
                        }
                        if (bitQ == EOF) break;
                        bitpos++;
                    }
                }

                pos = 0;
            }
        }

        if (!option_softin) free_buffers(&dsp);
        else {
            if (hdb.buf) { free(hdb.buf); hdb.buf = NULL; }
        }
    }
    else //if (rawhex)
    {
        char buffer_rawhex[2*(FRAME_LEN+AUX_LEN)+12];
        char *pbuf = NULL, *buf_sp = NULL;
        ui8_t frmbyte;
        int frameofs = 0, len, i;

        while (1 > 0) {

            memset(buffer_rawhex, 0, 2*(FRAME_LEN+AUX_LEN)+12);
            pbuf = fgets(buffer_rawhex, 2*(FRAME_LEN+AUX_LEN)+12, fp);
            if (pbuf == NULL) break;
            buffer_rawhex[2*(FRAME_LEN+AUX_LEN)] = '\0';
            buf_sp = strchr(buffer_rawhex, ' ');
            if (buf_sp != NULL && buf_sp-buffer_rawhex < 2*(FRAME_LEN+AUX_LEN)) {
                buffer_rawhex[buf_sp-buffer_rawhex] = '\0';
                for (i = buf_sp-buffer_rawhex+1; i < 2*(FRAME_LEN+AUX_LEN); i++) buffer_rawhex[i] = '\0';
            }
            len = strlen(buffer_rawhex) / 2;
            if (len > pos_m10GPSweek+2) {
                for (i = 0; i < len; i++) { //%2x  SCNx8=%hhx(inttypes.h)
                    sscanf(buffer_rawhex+2*i, "%2hhx", &frmbyte);
                    // wenn ohne %hhx: sscanf(buffer_rawhex+rawhex*i, "%2x", &byte); frame[frameofs+i] = (ui8_t)byte;
                    gpx.frame_bytes[frameofs+i] = frmbyte;
                }
                print_frame(&gpx, len*8, 0);
            }
        }
    }

    fclose(fp);

    return 0;
}

