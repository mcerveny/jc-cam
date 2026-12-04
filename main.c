/*
SPDX-License-Identifier: MPL-2.0
SPDX-FileCopyrightText: 2023 Martin Cerveny <martin@c-home.cz>
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/time.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>

#include <libavformat/avformat.h>
#include <libavutil/dict.h>

#include <libavutil/channel_layout.h>
#include <libavutil/common.h>
#include <libavutil/frame.h>
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>

#define AGENT "agent"

#if !defined(CAMAUTH) || !defined(CAMPORT)
#error CAMAUTH and CAMPORT must be defined
#endif

enum NALUnitType
{
    NAL_TRAIL_N = 0,
    NAL_TRAIL_R = 1,
    NAL_TSA_N = 2,
    NAL_TSA_R = 3,
    NAL_STSA_N = 4,
    NAL_STSA_R = 5,
    NAL_RADL_N = 6,
    NAL_RADL_R = 7,
    NAL_RASL_N = 8,
    NAL_RASL_R = 9,
    NAL_BLA_W_LP = 16,
    NAL_BLA_W_RADL = 17,
    NAL_BLA_N_LP = 18,
    NAL_IDR_W_RADL = 19,
    NAL_IDR_N_LP = 20,
    NAL_CRA_NUT = 21,
    NAL_VPS = 32,
    NAL_SPS = 33,
    NAL_PPS = 34,
    NAL_AUD = 35,
    NAL_EOS_NUT = 36,
    NAL_EOB_NUT = 37,
    NAL_FD_NUT = 38,
    NAL_SEI_PREFIX = 39,
    NAL_SEI_SUFFIX = 40
};

#define PRINTDBG(message, ...) fprintf(stdout, "%s:%d: " message, __FILE__, __LINE__, ##__VA_ARGS__)
#define AV_API_CALL(fn)                               \
    do                                                \
    {                                                 \
        int ret__ = fn;                               \
        if (ret__ < 0)                                \
        {                                             \
            PRINTDBG("AVERROR " #fn "=>%x\n", ret__); \
            exit(1);                                  \
        }                                             \
    } while (0)

#define SIGN_BIT (0x80)  /* Sign bit for a A-law byte. */
#define QUANT_MASK (0xf) /* Quantization field mask. */
#define NSEGS (8)        /* Number of A-law segments. */
#define SEG_SHIFT (4)    /* Left shift for segment number. */
#define SEG_MASK (0x70)  /* Segment field mask. */
#define BIAS (0x84)      /* Bias for linear code. */

#define STREAM_TB (90000)
#define AUDIO_TB (8000)

#define VOLUME "VOLUME"

float ulaw[256];
int volume = 100;   // 0-100%

char netbuf[5 * 1024];

uint8_t vpacket[512 * 1024], *vpacket_dataptr;
float *aframe_dataptr;

AVFormatContext *muxer;

static int ulaw2linear(uint8_t u)
{
    int t;

    u = ~u;
    t = ((u & QUANT_MASK) << 3) + BIAS;
    t <<= ((unsigned)u & SEG_MASK) >> SEG_SHIFT;

    return (u & SIGN_BIT) ? (BIAS - t) : (t - BIAS);
}

void write_vpacket(uint32_t ts, AVStream *video_track)
{
    AVPacket *encoded_packet = av_packet_alloc();

    if (vpacket_dataptr - vpacket == 4)
        return;

    // PRINTDBG("WR %u %ld\n", ts, vpacket_dataptr - vpacket);
    //  write(f, vpacket, vpacket_dataptr-vpacket);

    encoded_packet->pts = encoded_packet->dts = ts;
    encoded_packet->stream_index = video_track->index;
    encoded_packet->data = vpacket;
    encoded_packet->size = vpacket_dataptr - vpacket;

    // PRINTDBG("PKTTSV: %lu %u\n", encoded_packet->pts, encoded_packet->size);

    AV_API_CALL(av_interleaved_write_frame(muxer, encoded_packet));
    av_packet_free(&encoded_packet);

    vpacket_dataptr = vpacket + 4;
}

int rw(int s, int netbuflen)
{
    while (write(s, netbuf, netbuflen) == -1)
    {
        if (errno == EINTR)
            continue;
        assert(0);
    }
    while ((netbuflen = read(s, netbuf, sizeof(netbuf))) == -1)
    {
        if (errno == EINTR)
            continue;
        assert(0);
    }
    return netbuflen;
}

int main(int argc, char *argv[])
{
    struct protoent *protoent;
    struct sockaddr_in sockaddr_in;
    int s;
    int netbuflen;
    int cseq = 1;
    int session;
    char camuri[256];

    printf("VERSION %s\n", VERSION);

    if (argc != 5)
    {
        printf("usage: %s data_path camname matid posid\n", argv[0]);
        return 1;
    }

    PRINTDBG("BUILDTIME %s\n", __TIMESTAMP_ISO__);

    for (uint16_t x = 0; x <= 255; x++)
    {
        // printf("%4d -> %10d %10f\n",  x, ulaw2linear(x), ((const int16_t)ulaw2linear(x))*(1.0f/ (1<<15)));
        ulaw[x] = ((const int16_t)ulaw2linear(x)) * (1.0f / (1 << 15));
    }

    char *path = argv[1];
    char *camname = argv[2];
    int matid = atoi(argv[3]), postition = atoi(argv[4]);

    // TODO: configurable "/profile0"
    snprintf(camuri, sizeof(camuri), "rtsp://%s:%d/profile0", camname, CAMPORT);
    PRINTDBG("%s\n", camuri);

    protoent = getprotobyname("tcp");
    assert(protoent);
    s = socket(AF_INET, SOCK_STREAM, protoent->p_proto);
    assert(s >= 0);
    struct hostent *cam = gethostbyname(camname);
    assert(cam);
    sockaddr_in.sin_addr.s_addr = ((struct in_addr *)(cam->h_addr_list[0]))->s_addr;
    sockaddr_in.sin_family = AF_INET;
    sockaddr_in.sin_port = htons(CAMPORT);
    assert(connect(s, (struct sockaddr *)&sockaddr_in, sizeof(sockaddr_in)) != -1);

    netbuflen = snprintf(netbuf, sizeof(netbuf), "OPTIONS %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: %s\r\n\r\n", camuri, cseq++, AGENT);
    rw(s, netbuflen);

    netbuflen = snprintf(netbuf, sizeof(netbuf), "DESCRIBE %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: %s\r\nAuthorization: Basic %s\r\nAccept: application/sdp\r\n\r\n", camuri, cseq++, AGENT, CAMAUTH);
    netbuflen = rw(s, netbuflen);
    netbuf[netbuflen] = '\0';
    char *sptr = strstr(netbuf, "Session: ");
    if (sptr)
        sscanf(sptr, "Session: %d", &session);
    else
        session = 0;

    netbuflen = snprintf(netbuf, sizeof(netbuf), "SETUP %s/track=v RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: %s\r\nAuthorization: Basic %s\r\nSession: %d\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n", camuri, cseq++, AGENT, CAMAUTH, session);
    rw(s, netbuflen);

    netbuflen = snprintf(netbuf, sizeof(netbuf), "SETUP %s/track=a RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: %s\r\nAuthorization: Basic %s\r\nSession: %d\r\nTransport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n\r\n", camuri, cseq++, AGENT, CAMAUTH, session);
    rw(s, netbuflen);

    netbuflen = snprintf(netbuf, sizeof(netbuf), "PLAY %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: %s\r\nAuthorization: Basic %s\r\nSession: %d\r\nRange: npt=0-\r\n\r\n", camuri, cseq++, AGENT, CAMAUTH, session);
    rw(s, netbuflen);

    int stat_sum = 0;
    netbuflen = 0;
    uint32_t stat_ts = 0;

    char fn[128], tfn[128];
    snprintf(fn, sizeof(fn) - 1, "%s/%s/", path, camname);
    mkdir(fn, 0755);
    uint64_t rts = 0;

    muxer = avformat_alloc_context();
    muxer->oformat = av_guess_format("mpegts", NULL, NULL);

    AVDictionary *opt = NULL;
    av_dict_set(&opt, "mpegts_flags", "+initial_discontinuity", 0);

    AVStream *video_track = avformat_new_stream(muxer, NULL);
    video_track->codecpar->codec_id = AV_CODEC_ID_HEVC;
    video_track->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    video_track->time_base = (AVRational){1, STREAM_TB};
    video_track->avg_frame_rate = (AVRational){25, 1};

    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    AVCodecContext *c = avcodec_alloc_context3(codec);
    c->sample_fmt = AV_SAMPLE_FMT_FLTP;
    c->bit_rate = 32000;
    c->sample_rate = 8000;
    av_channel_layout_copy(&c->ch_layout, &(AVChannelLayout)AV_CHANNEL_LAYOUT_MONO);
    c->time_base = (AVRational){1, AUDIO_TB};

    AV_API_CALL(avcodec_open2(c, codec, NULL));

    AVStream *audio_track = avformat_new_stream(muxer, NULL);
    AV_API_CALL(avcodec_parameters_from_context(audio_track->codecpar, c));
    audio_track->time_base = (AVRational){1, STREAM_TB};

    AVFrame *aframe = av_frame_alloc();
    aframe->sample_rate = c->sample_rate;
    aframe->format = AV_SAMPLE_FMT_FLTP;
    aframe->nb_samples = 1024;
    av_channel_layout_copy(&aframe->ch_layout, &c->ch_layout);
    aframe->time_base = c->time_base;
    AV_API_CALL(av_frame_get_buffer(aframe, 0));
    AV_API_CALL(av_frame_make_writable(aframe));

    AVPacket *apacket = av_packet_alloc();

    AV_API_CALL(av_dict_set(&muxer->metadata, "service_provider", "judocare.cz", 0));
    char svcname[128];
    sprintf(svcname, "JUDOCARE-MAT%d.%d", matid, postition);
    AV_API_CALL(av_dict_set(&muxer->metadata, "service_name", svcname, 0));

    av_dump_format(muxer, 0, NULL, 1);

    uint32_t lastidr_ts = UINT32_MAX, actual_ts = UINT32_MAX;

    vpacket_dataptr = vpacket;
    *(uint32_t *)vpacket_dataptr = htonl(1);
    vpacket_dataptr += 4;

    aframe_dataptr = (float *)aframe->data[0];
    int32_t avsync_offset = 0;
    int avsync_newidr = 0;

    while (1)
    {
        int ret = read(s, netbuf + netbuflen, sizeof(netbuf) - netbuflen);
        if (ret <= 0)
        {
            PRINTDBG("ERR %s %d\n", camname, ret);
            assert(ret > 0);
        }
        netbuflen += ret;
        if (netbuflen < 16)
        {
            PRINTDBG("LOG %s netbuflen<16\n", camname);
            continue;
        }

        uint8_t *netbuf_ptr = (uint8_t *)netbuf;

        while (netbuflen >= 16)
        {
            assert(*netbuf_ptr == '$');
            uint8_t ch = *(uint8_t *)(netbuf_ptr + 1);
            uint16_t len = ntohs(*(uint16_t *)(netbuf_ptr + 2));
            if (netbuflen <= len + 4)
            {
                // PRINTDBG("--- netbuflen %d len %d\n", netbuflen, len);
                break;
            }

            // int mark = (*(uint8_t *)(netbuf_ptr + (4 + 1)) & 0x80) == 0x80;
            // uint8_t type = *(uint8_t *)(netbuf_ptr + (4 + 1)) & 0x7f;
            // uint16_t seq = ntohs(*(uint16_t *)(netbuf_ptr + (4 + 2)));
            // uint32_t ssi = ntohl(*(uint32_t *)(netbuf_ptr+(4+8)));
            uint32_t ts = ntohl(*(uint32_t *)(netbuf_ptr + (4 + 4)));

            if (ch == 0)
            {

                if (ts >= stat_ts + (STREAM_TB * 20))
                {
                    // PRINTDBG("=================================================== %d\n", stat_sum/((ts-stat_ts)/STREAM_TB));
                    stat_sum = 0;
                    stat_ts = ts;
                }

                // PRINTDBG("%d %3d:%d %10d %10d %4d %d ts: %d\n",ch,type,mark,seq,ts,len-12,ts,ts-prev_ts);
                // prev_ts = ts;
                // PRINTDBG("V: ts: %10u len: %d\n", ts, len - 12);

                uint8_t nal_unit_type = ((*(netbuf_ptr + 16) & 0x7e) >> 1);

                if (nal_unit_type < 48)
                {
                    // Single NAL Unit Packets
                    // PRINTDBG("NALS %d\n",nal_unit_type);

                    if (nal_unit_type == NAL_VPS)
                    {
                        // start of refresh
                        struct timeval tv;
                        gettimeofday(&tv, NULL);
                        rts = 1000ull * tv.tv_sec + tv.tv_usec / 1000;
                        PRINTDBG("CHUNK %s %lx %d\n", camname, rts, volume);

                        // if (actual_ts != UINT32_MAX && actual_ts + 1 != ts)
                        //     PRINTDBG("ERR %s %lx %u %u\n", camname, rts, actual_ts, ts);
                        assert(actual_ts != ts);
                        write_vpacket(actual_ts, video_track);
                        actual_ts = ts;

                        if (lastidr_ts < UINT32_MAX)
                        {

                            AV_API_CALL(av_write_trailer(muxer));
                            AV_API_CALL(avio_close(muxer->pb));
                            rename(tfn, fn);
                        }
                        lastidr_ts = ts;
                        avsync_newidr = 1;

                        snprintf(fn, sizeof(fn) - 1, "%s/%s/%s", path, camname, VOLUME);
                        FILE *volumefn = fopen(fn, "r");
                        if (volumefn) {
                            if (fscanf(volumefn, "%i", &volume)!=1) volume = 100;
                            fclose(volumefn);
                        } else volume = 100;

                        snprintf(fn, sizeof(fn) - 1, "%s/%s/%lx.ts", path, camname, rts);
                        strcpy(tfn, fn);
                        strcat(tfn, "_");

                        AV_API_CALL(avio_open(&muxer->pb, tfn, AVIO_FLAG_WRITE));
                        AV_API_CALL(avformat_write_header(muxer, &opt));
                    }

                    if (actual_ts != ts)
                    {
                        //     if (actual_ts + 1 != ts)
                        //         PRINTDBG("ERR %s %lx %u %u\n", camname, rts, actual_ts, ts);
                        write_vpacket(actual_ts, video_track);
                    }

                    assert(vpacket_dataptr - vpacket + len - 12 + 4 < sizeof(vpacket));
                    bcopy(netbuf_ptr + 16, vpacket_dataptr, len - 12);
                    vpacket_dataptr += len - 12;
                    stat_sum += len - 12 + 2;

                    if (actual_ts == ts || 1)
                    {
                        // TODO: check why
                        // PRINTDBG("continue\n");
                        *(uint32_t *)vpacket_dataptr = htonl(1);
                        vpacket_dataptr += 4;
                    }
                    actual_ts = ts;
                }
                else if (nal_unit_type == 49)
                {
                    // Fragmentation Units

                    if (*(netbuf_ptr + 18) & 0x80)
                    {

                        if (actual_ts != ts)
                        {
                            // if (actual_ts + 1 != ts)
                            //     PRINTDBG("ERR %s %lx %u %u\n", camname, rts, actual_ts, ts);
                            write_vpacket(actual_ts, video_track);
                            actual_ts = ts;
                        }

                        // new_nal
                        *(uint16_t *)vpacket_dataptr = htons(((*(netbuf_ptr + 16) & 0x1) << 8) | ((*(netbuf_ptr + 18) & 0x3f) << 9) | (*(netbuf_ptr + 17)));
                        vpacket_dataptr += 2;

                        // uint8_t nal_unit_type = ((*(vpacket_dataptr - 2) & 0x7e) >> 1);
                        // PRINTDBG("NALC %d\n",nal_unit_type);
                        stat_sum += 2 + 4;
                    }

                    assert(actual_ts == ts);
                    assert(vpacket_dataptr - vpacket + len - 12 - 3 < sizeof(vpacket));
                    bcopy(netbuf_ptr + 16 + 3, vpacket_dataptr, len - 12 - 3);
                    vpacket_dataptr += len - 12 - 3;
                    // PRINTDBG("ADD: %d off %ld\n", len-12-3, vpacket_dataptr-vpacket);
                    stat_sum += len - 12 - 3;
                }
                else
                    assert(0);
            }
            else if (ch == 2)
            {
                // PRINTDBG("A: %d %3d:%d seq: %10d ts: %10u len: %d\n", ch, type, mark, seq, ts, len - 12);

                if (avsync_newidr)
                {
                    avsync_offset = lastidr_ts - (uint32_t)(av_rescale_q(ts, c->time_base, audio_track->time_base));
                    avsync_newidr = 0;
                }
                // PRINTDBG("A: ts: %10u len: %d\n", ts, len - 12);

                int asample_len = len - 12;
                uint8_t *copy_ptr = netbuf_ptr + (4 + 12);

                while (asample_len > 0)
                {
                    int copy_len = aframe->nb_samples - (aframe_dataptr - (float *)aframe->data[0]);
                    if (copy_len > asample_len)
                        copy_len = asample_len;

                    for (int i = 0; i < copy_len; i++)
                        *aframe_dataptr++ = ulaw[(*copy_ptr++)];
                    asample_len -= copy_len;
                    aframe->pts = ts + copy_len; // end of sample 1/8000 in bytes

                    if (aframe_dataptr - (float *)aframe->data[0] == aframe->nb_samples)
                    {
                        // PRINTDBG("FRMTSA: %lu\n", aframe->pts);
                        if (volume < 100)
                            for (int i=0; i<aframe->nb_samples; i++)
                                ((float *)aframe->data[0])[i] *= (float)volume/100.0;

                        AV_API_CALL(avcodec_send_frame(c, aframe));

                        int aflush = 1;
                        while (aflush)
                        {
                            switch (avcodec_receive_packet(c, apacket))
                            {
                            case 0:
                                apacket->time_base = audio_track->time_base;
                                apacket->pts = (uint32_t)(av_rescale_q(apacket->pts, c->time_base, audio_track->time_base) + avsync_offset);
                                apacket->dts = (uint32_t)(av_rescale_q(apacket->dts, c->time_base, audio_track->time_base) + avsync_offset);
                                apacket->stream_index = audio_track->index;
                                // PRINTDBG("PKTTSA: %lu %u\n", apacket->pts, apacket->size);

                                AV_API_CALL(av_interleaved_write_frame(muxer, apacket));

                                av_packet_unref(apacket);
                                break;

                            case AVERROR(EAGAIN):
                            case AVERROR_EOF:
                                aflush = 0;
                                break;
                            default:
                                PRINTDBG("ERR encoding audio frame\n");
                                aflush = 0;
                            }
                        }

                        aframe_dataptr = (float *)aframe->data[0];
                    }
                }
            }

            netbuf_ptr += len + 4;
            netbuflen -= len + 4;
        }
        memmove(netbuf, netbuf_ptr, netbuflen);
    }

    av_packet_free(&apacket);
    av_frame_free(&aframe);

    return 0;
}
