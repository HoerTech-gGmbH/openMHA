// This file is part of the HörTech Open Master Hearing Aid (openMHA)
// Copyright © 2006 2008 2009 2010 2011 2013 2014 2015 2018 2019 HörTech gGmbH
// Copyright © 2020 HörTech gGmbH
//
// openMHA is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as published by
// the Free Software Foundation, version 3 of the License.
//
// openMHA is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License, version 3 for more details.
//
// You should have received a copy of the GNU Affero General Public License, 
// version 3 along with openMHA.  If not, see <http://www.gnu.org/licenses/>.

#include "mha_io_ifc.h"
#include "mha_toolbox.h"
#include "mha_signal.hh"
#include "mha_events.h"
#include "mha_io_utils.hh"
#include <math.h>
#include <unistd.h>
#include <alsa/asoundlib.h>
#include <time.h>
#include <limits>

#define DBG(x) fprintf(stderr,"%s:%d\n",__FILE__,__LINE__)

//MHAIOalsa can at the moment only handle little endian. NOTE: If we cross compile for big endian system, this check will also fail
#ifdef __BYTE_ORDER__
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,"MHAIOalsa only works on little endian systems");
#else
static_assert(false, "Can not check for byte order")
#endif


class alsa_base_t {
public:
    alsa_base_t():pcm(nullptr),partial_transfers(0),device_errors(0){};
    virtual ~alsa_base_t()=default;
    /** start puts alsa device in usable state */
    virtual void start()=0;
    /** stop informs alsa device that we do not need any more samples
     * / will not provide any more samples */
    virtual void stop()=0;
    /** read audio samples from the device into an internal mha_wave_t
     * buffer, then update the pointer given as parameter to point to
     * the internal structure.  Converts sound samples from the integer
     * data type provided by the sound card to floating-point values
     * needed by the MHA in the range [-1.0,1.0] */
    virtual bool read(mha_wave_t**)=0;
    /** write audio samples from the given waveform buffer to the sound device.
     * converts the floating point values coming from the MHA to the integer
     * samples required by the sound card.*/
    virtual bool write(mha_wave_t*)=0;
    /** The underlying alsa handle to this sound card. */
    snd_pcm_t* pcm;

    /** Number of read or write calls that transferred fewer frames than
     * requested and were completed with a further call. */
    unsigned long partial_transfers;
    /** Number of transfers that failed with a device error (EIO, EBADFD,
     * ESTRPIPE) and were answered with a device restart. */
    unsigned long device_errors;
protected:
    /** A device error is answered like an xrun, after a 10 ms pause so a
     * SCHED_FIFO caller cannot spin if the device keeps failing. */
    bool recoverable(long err) {
        if (err != -EIO and err != -EBADFD and err != -ESTRPIPE)
            return false;
        ++device_errors;
        struct timespec pause = {0, 10000000};
        nanosleep(&pause, nullptr);
        return true;
    }
    /** Longest time one fragment may wait for the device before the
     * wait is answered like an xrun. */
    static constexpr long wait_limit_ms = 1000;
    /** A wait shorter than this returned at once: the device reported
     * readiness without waiting. */
    static constexpr long at_once_us = 50;
    /** A transfer moved no frames: wait until the device is ready. The
     * PCM is non-blocking, so this is where the audio thread waits, and
     * the wait is bounded: a device that makes no progress within
     * wait_limit_ms gives false (restart) instead of a hung thread.
     * idle_us adds up the waits of one fragment. A device error from the
     * wait is counted and paused like one from a transfer. at_once is
     * set when a wait returned at once; the caller clears it when frames
     * move. Only a second wait in a row that returns at once with no
     * frames moved in between is followed by a 1 ms pause, so a
     * SCHED_FIFO caller cannot spin, while a real short wait (a small
     * period) is never lengthened. */
    bool wait_ready(long& idle_us, bool& at_once) {
        if (idle_us >= wait_limit_ms * 1000)
            return false;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        const long left_ms = (wait_limit_ms * 1000 - idle_us + 999) / 1000;
        const int ready = snd_pcm_wait(pcm, int(left_ms));
        if (ready < 0) {
            recoverable(ready); // counts a device error and pauses 10 ms
            return false;
        }
        if (ready == 0)
            return false;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        long us = (t1.tv_sec - t0.tv_sec) * 1000000 +
            (t1.tv_nsec - t0.tv_nsec) / 1000;
        if (us < at_once_us) {
            if (at_once) {
                struct timespec pause = {0, 1000000};
                nanosleep(&pause, nullptr);
                us += 1000;
            }
            at_once = true;
        } else {
            at_once = false;
        }
        idle_us += us > 0 ? us : 1;
        return true;
    }
};

/** Parser variables corresponding to one alsa device.  ALSA separates
 * audio capture and audio playback into two different devices that have
 * to be opened separately. This class encapsulates the parser
 * variables that pertain to one such direction.
 */
class alsa_dev_par_parser_t : public MHAParser::parser_t
{
public:
    /** Constructor inserts the parser variables into this sub-parser.
     * @param stream_dir capture or playback
     */
    alsa_dev_par_parser_t(snd_pcm_stream_t stream_dir);
    /** Name of the device in the alsa world, like "hw:0.0", "default", etc */
    MHAParser::string_t device;

    /** Number of buffers of fragsize to hold in the alsa buffer.
     * Usually 2, the minimum possible. */
    MHAParser::int_t nperiods;
    /** Remember the direction (capture/playback) of this device */
    snd_pcm_stream_t stream_dir;
};

/** Our representation of one alsa device.  We can start and stop the device,
 * and depending on the direction, read or write samples. */
template <typename T>
class alsa_t : public alsa_base_t
{
public:
    /** Constructor receives the parameters for this device.  It opens
     * the sound device using the alsa library and selects the given
     * parameters, but does not yet start the sound device to perform
     * real I/O.
     * @param par      our parser variable aggregator (containing direction,
     *                 device name, and number of periods to place in alsa
     *                 buffer)
     * @param rate     sampling rate in Hz
     * @param fragsize samples per block per channel
     * @param channels number of audio channels to open
     */
    alsa_t(const alsa_dev_par_parser_t& par,
           unsigned int rate,
           unsigned int fragsize,
           unsigned int channels);
    /** Destructor closes the sound device. */
    ~alsa_t();
    /** start puts alsa device in usable state */
    void start() override;
    /** stop informs alsa device that we do not need any more samples
     * / will not provide any more samples */
    void stop() override;
    /** read audio samples from the device into an internal mha_wave_t
     * buffer, then update the pointer given as parameter to point to
     * the internal structure.  Converts sound samples from the integer
     * data type provided by the sound card to floating-point values
     * needed by the MHA in the range [-1.0,1.0] */
    bool read(mha_wave_t**) override;
    /** write audio samples from the given waveform buffer to the sound device.
     * converts the floating point values coming from the MHA to the integer
     * samples required by the sound card.*/
    bool write(mha_wave_t*) override;

private:
    unsigned int channels;
    unsigned int fragsize;
    T * buffer;
    std::vector<mha_real_t> frame_data;
    /** internal buffer to store sound samples coming from the sound card. */
    MHASignal::waveform_t wave;
    const mha_real_t gain;
    const mha_real_t invgain;
    snd_pcm_format_t pcm_format;
};

template <typename T>
bool alsa_t<T>::read(mha_wave_t** s)
{
    unsigned k, ch;
    snd_pcm_sframes_t cnt;
    *s = &wave;
    clear(wave);
    // A short read is not an overrun: ALSA may return fewer frames than
    // requested (e.g. QNX io-snd delivers its own period size). Keep
    // reading until the fragment is complete; only -EPIPE is an overrun.
    snd_pcm_uframes_t done = 0;
    long idle_us = 0;
    bool at_once = false;
    while (done < fragsize) {
        cnt = snd_pcm_readi(pcm, buffer + channels * done, fragsize - done);
        if (cnt == -EPIPE)
            return false;
        if (cnt == -EAGAIN or cnt == 0) {
            if (!wait_ready(idle_us, at_once))
                return false;
            continue;
        }
        if (cnt == -EINTR)
            continue;
        if (cnt < 0 and recoverable(cnt))
            return false;
        if( cnt < 0 )
            throw MHA_Error(__FILE__,__LINE__,
                            "Read failed: %s",snd_strerror(cnt));
        if (done + cnt < fragsize)
            ++partial_transfers;
        done += cnt;
        at_once = false;
    }
    for(k=0;k<fragsize;k++)
        for(ch=0;ch<channels;ch++)
            wave(k,ch) = gain * buffer[channels*k+ch];
    return true;
}

template <typename T>
bool alsa_t<T>::write(mha_wave_t* s)
{
    unsigned int k, ch;
    snd_pcm_sframes_t cnt;
    if (s)
        for(k=0;k<fragsize;k++)
            for(ch=0;ch<channels;ch++){
                buffer[channels*k+ch]=mhaioutils::to_int_clamped<T>(value(s,k,ch));
            }
    else
        for(k=0;k<fragsize;k++)
            for(ch=0;ch<channels;ch++)
                buffer[channels*k+ch] = 0;
    // A short write is not an underrun: write the rest of the fragment.
    // Only -EPIPE is an underrun.
    snd_pcm_uframes_t done = 0;
    long idle_us = 0;
    bool at_once = false;
    while (done < fragsize) {
        cnt = snd_pcm_writei(pcm, buffer + channels * done, fragsize - done);
        if (cnt == -EPIPE)
            return false;
        if (cnt == -EAGAIN or cnt == 0) {
            if (!wait_ready(idle_us, at_once))
                return false;
            continue;
        }
        if (cnt == -EINTR)
            continue;
        if (cnt < 0 and recoverable(cnt))
            return false;
        if (cnt < 0)
            throw MHA_Error(__FILE__,__LINE__,
                            "Write failed: %s",snd_strerror(cnt));
        if (done + cnt < fragsize)
            ++partial_transfers;
        done += cnt;
        at_once = false;
    }
    return true;
}
template <typename T>
void alsa_t<T>::start()
{
    int err;
    if( (err = snd_pcm_start(pcm) ) < 0 )
        throw MHA_Error(__FILE__,__LINE__,"Unable to start device: %s",
                        snd_strerror(err));
}
template <typename T>
void alsa_t<T>::stop()
{
    int err;
    if( (err = snd_pcm_drop(pcm) ) < 0 )
        throw MHA_Error(__FILE__,__LINE__,"Unable to stop device: %s",
                        snd_strerror(err));
}
template <typename T>
alsa_t<T>::alsa_t(const alsa_dev_par_parser_t& par,
               unsigned int rate,
               unsigned int fragsize_,
               unsigned int channels_)
    : alsa_base_t(),
      channels(channels_),
      fragsize(fragsize_),
      buffer(nullptr),
      frame_data(channels,0),
      wave(fragsize,channels),
      gain(-1.0f/std::numeric_limits<T>::min()),
      invgain(1.0f/gain)
{
    if( std::is_same<T,int32_t>::value) {
        pcm_format=SND_PCM_FORMAT_S32_LE;
    }
    else if( std::is_same<T,int16_t>::value) {
        pcm_format=SND_PCM_FORMAT_S16_LE;
    }
    else {
        throw MHA_Error(__FILE__,__LINE__,"Unknown PCM sample format");
    }
    int err;
    if( (err = snd_pcm_open(&pcm,par.device.data.c_str(),par.stream_dir,0)) < 0 )
        throw MHA_Error(__FILE__,__LINE__,
                        "Unable to open device \"%s\" for %s: %s",
                        par.device.data.c_str(),
                        (par.stream_dir==SND_PCM_STREAM_CAPTURE)?"capture":"playback",
                        snd_strerror(err));
    try{
        snd_pcm_hw_params_t* params;
        snd_pcm_hw_params_malloc(&params);
        try{
            if( (err = snd_pcm_hw_params_any(pcm,params)) < 0 )
                throw MHA_Error(__FILE__,__LINE__,
                                "Unable to fill hw params for %s: %s\n",
                                par.device.data.c_str(), snd_strerror(err));
            if( (err = snd_pcm_hw_params_set_channels(
                                                      pcm,params,
                                                      channels)) < 0 )
                throw MHA_Error(__FILE__,__LINE__,
                                "Unable to set channel number for %s: %s",
                                par.device.data.c_str(), snd_strerror(err));
            if( (err = snd_pcm_hw_params_set_rate(pcm,params,rate,0)) < 0 )
                throw MHA_Error(__FILE__,__LINE__,
                                "The device %s does not support %u Hz sampling rate: %s",
                                par.device.data.c_str(),rate,snd_strerror(err));
            if( (err = snd_pcm_hw_params_set_period_size(pcm,params,fragsize,0)) < 0 )
                throw MHA_Error(__FILE__,__LINE__,
                                "Unable to set %s to period size to %u: %s",
                                par.device.data.c_str(),fragsize,snd_strerror(err));
            if( (err = snd_pcm_hw_params_set_format(pcm,params,pcm_format)) < 0 )
                throw MHA_Error(__FILE__,__LINE__,
                                "Unable to set sample format on %s to %i bits signed int: %s",
                                par.device.data.c_str(),
                                pcm_format==SND_PCM_FORMAT_S16_LE ? 16 : 32,
                                snd_strerror(err));
            if( (err = snd_pcm_hw_params_set_access(pcm,params,SND_PCM_ACCESS_RW_INTERLEAVED))<0)
                throw MHA_Error(__FILE__,__LINE__,
                                "Unable to set access mode (%s): %s",
                                par.device.data.c_str(),snd_strerror(err));
            {
                unsigned int actual_periods = par.nperiods.data;
                int direction = 0;
                if( (err = snd_pcm_hw_params_set_periods_min(pcm,params,&actual_periods,&direction))<0)
                    throw MHA_Error(__FILE__,__LINE__,
                                    "Unable to set nperiods to %d (%s): %s",
                                    par.nperiods.data, par.device.data.c_str(),snd_strerror(err));
                if( (err = snd_pcm_hw_params_set_periods_first(pcm,params, &actual_periods,&direction))<0)
                    throw MHA_Error(__FILE__,__LINE__,
                                    "Unable to set nperiods to %d (actual %u|%d) (%s): %s",
                                    par.nperiods.data, actual_periods, direction, par.device.data.c_str(),snd_strerror(err));
                if (int(actual_periods) != par.nperiods.data)
                    printf("Info: Configuring alsa device with %u periods but using only %d. Configuring with %d is not supported\n", actual_periods,  par.nperiods.data,  par.nperiods.data);
            }

            if( (err = snd_pcm_hw_params(pcm, params)) < 0 )
                throw MHA_Error(__FILE__,__LINE__,
                                "Unable to set hw params for %s: %s\n",
                                par.device.data.c_str(), snd_strerror(err));
            // Non-blocking transfers: read() and write() wait through
            // wait_ready(), which bounds the wait, so a device that stops
            // answering cannot hang the audio thread.
            if( (err = snd_pcm_nonblock(pcm, 1)) < 0 )
                throw MHA_Error(__FILE__,__LINE__,
                                "Unable to set %s non-blocking: %s",
                                par.device.data.c_str(), snd_strerror(err));
            snd_pcm_hw_params_free( params );
        }
        catch(...){
            snd_pcm_hw_params_free( params );
            throw;
        }
        buffer = new T[channels*fragsize];
    }
    catch( ... ){
        snd_pcm_close(pcm);
        throw;
    }
}
template <typename T>
alsa_t<T>::~alsa_t()
{
    snd_pcm_close( pcm );
    delete [] buffer;
    buffer = 0;
}

/**
    \brief MHA IO interface class for ALSA IO
*/
class io_alsa_t : public MHAParser::parser_t
{
public:
    /** Constructor, receives the callback handles to interact with
     * the MHA framework. */
    io_alsa_t(unsigned int fragsize,
              float samplerate,
              IOProcessEvent_t proc_event,
              void* proc_handle,
              IOStartedEvent_t start_event,
              void* start_handle,
              IOStoppedEvent_t stop_event,
              void* stop_handle);
    /** Called after the framework has perpared the processing plugins
     * and the number of input and output channels are fixed. */
    template<typename T=void>
    void prepare(int,int);

    /** MHA framework leaves prepared state. */
    void release();

    /** MHA framework calls this function when signal processing should start. */
    void start();

    /** MHA framework calls this function when signal processing should stop. */
    void stop();

    /** MHAIOAlsa uses a separate thread that calls the alsa
     * read and write functions to read and write audio samples, these
     * functions are blocking until samples can be read or written.
     * This is the start function of that thread. */
    static void* thread_start(void* h);
private:
    void process();
    bool b_process;
    unsigned int fw_fragsize;
    unsigned int fw_samplerate;
    IOProcessEvent_t proc_event;
    void* proc_handle;
    IOStartedEvent_t start_event;
    void* start_handle;
    IOStoppedEvent_t stop_event;
    void* stop_handle;
    alsa_base_t* dev_in;
    alsa_base_t* dev_out;
    pthread_t proc_thread;
    alsa_dev_par_parser_t p_in;
    alsa_dev_par_parser_t p_out;
    MHAParser::bool_t pcmlink;
    MHAParser::int_t priority;
    MHAParser::kw_t format;
    MHAParser::int_mon_t alsa_start_counter;
    /** Restarts caused by a failed capture read (overrun). */
    MHAParser::int_mon_t in_xruns;
    /** Restarts caused by a failed playback write (underrun). */
    MHAParser::int_mon_t out_xruns;
    /** Read and write calls completed with a further call (not dropouts). */
    MHAParser::int_mon_t partial_transfers;
    /** Blocks read, processed and written since start. With the block
     * rate this gives the audio lost to dropouts, which
     * alsa_start_counter (one count per restart) does not. */
    MHAParser::int_mon_t processed_blocks;
    /** Restarts caused by device errors (see alsa_base_t::device_errors). */
    MHAParser::int_mon_t device_errors;
    MHAEvents::patchbay_t<io_alsa_t> patchbay;
};

void* io_alsa_t::thread_start(void* h)
{
    ((io_alsa_t*)h)->process();
    return NULL;
}

void io_alsa_t::process()
{
    mha_wave_t* s = 0;
    bool devices_running = false;
    try{
        if( start_event )
            start_event(start_handle);
        while( b_process ){
            if (devices_running == false) {
                snd_pcm_drop(dev_in->pcm);
                snd_pcm_drop(dev_out->pcm);
                snd_pcm_prepare(dev_in->pcm);
                snd_pcm_prepare(dev_out->pcm);
                for (int i = 0; i < p_out.nperiods.data; ++i)
                    dev_out->write(0);
                // Start capture explicitly: with non-blocking transfers,
                // do not rely on the first read to start the stream.
                snd_pcm_start(dev_in->pcm);
                alsa_start_counter.data++;
                device_errors.data =
                    dev_in->device_errors + dev_out->device_errors;
                devices_running = true;
            }
            if (!dev_in->read(&s)) {
                in_xruns.data++;
                devices_running = false;
                continue;
            }
            if( b_process ){
                proc_event(proc_handle,s,&s);
                if (!dev_out->write(s)){
                    out_xruns.data++;
                    devices_running = false;
                } else {
                    processed_blocks.data++;
                }
                partial_transfers.data =
                    dev_in->partial_transfers + dev_out->partial_transfers;
            }
        }
        if( stop_event ){
            stop_event(stop_handle,0,0);
        }
    }
    catch( MHA_Error& e){
        b_process = false;
        if( stop_event )
            stop_event(stop_handle,0,1);
        std::cerr << Getmsg(e) << std::endl;
    }
    // This runs on the processing thread: an exception escaping here
    // calls std::terminate. After a device error, snd_pcm_drop can fail
    // too (seen on QNX io-snd after "Read failed: Input/output error").
    for (alsa_base_t* dev : {dev_in, dev_out}) {
        try {
            dev->stop();
        }
        catch (MHA_Error& e) {
            std::cerr << Getmsg(e) << std::endl;
        }
    }
}

void io_alsa_t::start()
{
    processed_blocks.data = 0; // "since start": not the previous run's blocks
    b_process = true;
    pthread_create(&proc_thread,NULL,&thread_start,this);
    if( priority.data >= 0 ){
        struct sched_param sp;
        sp.sched_priority = priority.data;
        pthread_setschedparam( proc_thread, SCHED_FIFO, &sp);
    }
}

void io_alsa_t::stop()
{
    b_process = false;
    pthread_join(proc_thread,NULL);
}

/** \brief open pcm streams */
template<typename T>
void io_alsa_t::prepare(int nch_in,int nch_out)
{
    int err;
        dev_in = new alsa_t<T>(p_in,fw_samplerate,fw_fragsize,nch_in);
        try{
            dev_out = new alsa_t<T>(p_out,fw_samplerate,fw_fragsize,nch_out);
            try{
                if( pcmlink.data ){
                    if( (err = snd_pcm_link( dev_in->pcm, dev_out->pcm ) ) < 0 )
                        throw MHA_Error(__FILE__,__LINE__,
                                        "Unable to link PCMs: %s",
                                        snd_strerror(err));
                }
            }
            catch(...){
                delete dev_out;
                throw;
            }
        }
        catch(...){
            delete dev_in;
            throw;
        }
}

template<>
void io_alsa_t::prepare<void>(int nch_in,int nch_out)
{
    switch(format.data.get_index()){
    case 0:
        prepare<int32_t>(nch_in,nch_out);
        break;
    case 1:
        prepare<int16_t>(nch_in,nch_out);
        break;
    default:
        throw MHA_Error(__FILE__,__LINE__,"Unknown pcm format: %zu",format.data.get_index());
        break;
    }
}

void io_alsa_t::release()
{
    delete dev_in;
    delete dev_out;
}

io_alsa_t::io_alsa_t(unsigned int ifragsize,
                     float isamplerate,
                     IOProcessEvent_t iproc_event,
                     void* iproc_handle,
                     IOStartedEvent_t istart_event,
                     void* istart_handle,
                     IOStoppedEvent_t istop_event,
                     void* istop_handle)
    : MHAParser::parser_t("ALSA client"),
    b_process(false),
    fw_fragsize(ifragsize),
    fw_samplerate((unsigned int)isamplerate),
    proc_event(iproc_event),
    proc_handle(iproc_handle),
    start_event(istart_event),
    start_handle(istart_handle),
    stop_event(istop_event),
    stop_handle(istop_handle),
    p_in(SND_PCM_STREAM_CAPTURE),
    p_out(SND_PCM_STREAM_PLAYBACK),
    pcmlink("link PCM devices","yes"),
    priority("Set SCHED_FIFO priority of processing thread\n"
             "or -1 for no realtime scheduling","-1","[-1,99]"),
    format("PCM sample format","S32_LE","[S32_LE S16_LE]"),
    alsa_start_counter("alsa is started on startup and for every dropout."),
    in_xruns("dropouts caused by a failed capture read (overrun)"),
    out_xruns("dropouts caused by a failed playback write (underrun)"),
    partial_transfers("reads and writes that returned fewer frames than\n"
                      "requested and were completed (not dropouts)"),
    processed_blocks("blocks processed and written since the last start\n"
                     "(compare with elapsed time times srate / fragsize\n"
                     "to find lost audio)"),
    device_errors("restarts caused by a device error (EIO, EBADFD, ESTRPIPE)")
{
    insert_item("in",&p_in);
    insert_item("out",&p_out);
    insert_item("priority",&priority);
    insert_item("format",&format);
    insert_item("link",&pcmlink);
    insert_member(alsa_start_counter);
    insert_member(in_xruns);
    insert_member(out_xruns);
    insert_member(partial_transfers);
    insert_member(processed_blocks);
    insert_member(device_errors);
    alsa_start_counter.data = 0;
    in_xruns.data = 0;
    out_xruns.data = 0;
    partial_transfers.data = 0;
    processed_blocks.data = 0;
    device_errors.data = 0;
}

alsa_dev_par_parser_t::alsa_dev_par_parser_t(snd_pcm_stream_t _stream_dir)
    : device(std::string("device name of the alsa PCM device for audio ") +
             (_stream_dir == SND_PCM_STREAM_PLAYBACK ? "playback" : "capture"),
             ""),
      nperiods("number of periods in alsa buffer","2","[2,]"),
      stream_dir(_stream_dir)
{
    insert_member(device);
    insert_member(nperiods);
}


#define ERR_SUCCESS 0
#define ERR_IHANDLE -1
#define ERR_USER -1000

#define MAX_USER_ERR 0x500
static char user_err_msg[MAX_USER_ERR];

extern "C" {

#ifdef MHA_STATIC_PLUGINS
#define IOInit               MHA_STATIC_MHAIOalsa_IOInit
#define IOPrepare            MHA_STATIC_MHAIOalsa_IOPrepare
#define IOStart              MHA_STATIC_MHAIOalsa_IOStart
#define IOStop               MHA_STATIC_MHAIOalsa_IOStop
#define IORelease            MHA_STATIC_MHAIOalsa_IORelease
#define IOSetVar             MHA_STATIC_MHAIOalsa_IOSetVar
#define IOStrError           MHA_STATIC_MHAIOalsa_IOStrError
#define IODestroy            MHA_STATIC_MHAIOalsa_IODestroy
#define dummy_interface_test MHA_STATIC_MHAIOalsa_dummy_interface_test
#else
#define IOInit               MHA_DYNAMIC_IOInit
#define IOPrepare            MHA_DYNAMIC_IOPrepare
#define IOStart              MHA_DYNAMIC_IOStart
#define IOStop               MHA_DYNAMIC_IOStop
#define IORelease            MHA_DYNAMIC_IORelease
#define IOSetVar             MHA_DYNAMIC_IOSetVar
#define IOStrError           MHA_DYNAMIC_IOStrError
#define IODestroy            MHA_DYNAMIC_IODestroy
#define dummy_interface_test MHA_DYNAMIC_dummy_interface_test
#endif

    // The following functions are part of the API that every MHA IO
    // library exposes.  These functions are called by the MHA framework.

    /** IO library initialization function, called by framework after
     * loading this IO library into the MHA process.  Gives plugin
     * callback functions and callback handles to interact with the
     * MHA framework.
     * @param handle output parameter. IO library returns pointer to
     *               void to the caller via this parameter.  All other
     *               function calls from the MHA framework will use
     *               this handle. */
    int IOInit(int fragsize,
               float samplerate,
               IOProcessEvent_t proc_event,
               void* proc_handle,
               IOStartedEvent_t start_event,
               void* start_handle,
               IOStoppedEvent_t stop_event,
               void* stop_handle,
               void** handle)
    {
        if( !handle )
            return ERR_IHANDLE;
        try{
            io_alsa_t* cl = new io_alsa_t(fragsize,samplerate,proc_event,proc_handle,start_event,start_handle,stop_event,stop_handle);
            *handle = (void*)cl;
            return ERR_SUCCESS;
        }
        catch( MHA_Error& e ){
            strncpy( user_err_msg, Getmsg(e), MAX_USER_ERR-1 );
            user_err_msg[MAX_USER_ERR-1] = 0;
            return ERR_USER;
        }
    }

    /** IO library prepare function, called after the MHA prepared the
     * processing plugins. */
    int IOPrepare(void* handle,int nch_in,int nch_out){
        if( !handle )
            return ERR_IHANDLE;
        try{
            ((io_alsa_t*)handle)->prepare(nch_in,nch_out);
            return ERR_SUCCESS;
        }
        catch( MHA_Error& e ){
            strncpy( user_err_msg, Getmsg(e), MAX_USER_ERR-1 );
            user_err_msg[MAX_USER_ERR-1] = 0;
            return ERR_USER;
        }
    }

    int IOStart(void* handle){
        if( !handle )
            return ERR_IHANDLE;
        try{
            ((io_alsa_t*)handle)->start();
            return ERR_SUCCESS;
        }
        catch( MHA_Error& e ){
            strncpy( user_err_msg, Getmsg(e), MAX_USER_ERR-1 );
            user_err_msg[MAX_USER_ERR-1] = 0;
            return ERR_USER;
        }
    }

    int IOStop(void* handle){
        if( !handle )
            return ERR_IHANDLE;
        try{
            ((io_alsa_t*)handle)->stop();
            return ERR_SUCCESS;
        }
        catch( MHA_Error& e ){
            strncpy( user_err_msg, Getmsg(e), MAX_USER_ERR-1 );
            user_err_msg[MAX_USER_ERR-1] = 0;
            return ERR_USER;
        }
    }

    int IORelease(void* handle){
        if( !handle )
            return ERR_IHANDLE;
        try{
            ((io_alsa_t*)handle)->release();
            return ERR_SUCCESS;
        }
        catch( MHA_Error& e ){
            strncpy( user_err_msg, Getmsg(e), MAX_USER_ERR-1 );
            user_err_msg[MAX_USER_ERR-1] = 0;
            return ERR_USER;
        }
    }

    int IOSetVar(void* handle,const char *command,char *retval,unsigned int maxretlen)
    {
        if( !handle )
            return ERR_IHANDLE;
        try{
            ((io_alsa_t*)handle)->parse(command,retval,maxretlen);
            return ERR_SUCCESS;
        }
        catch(MHA_Error& e){
            strncpy( user_err_msg, Getmsg(e), MAX_USER_ERR-1 );
            user_err_msg[MAX_USER_ERR-1] = 0;
            return ERR_USER;
        }
    }

    const char* IOStrError(void*,int err)
    {
        switch( err ){
        case ERR_SUCCESS :
            return "Success";
        case ERR_IHANDLE :
            return "Invalid handle.";
        case ERR_USER :
            return user_err_msg;
        default :
            return "Unknown error.";
        }
    }

    void IODestroy(void* handle)
    {
        if( !handle )
            return;
        delete (io_alsa_t*)handle;
    }

    void dummy_interface_test(void){
#ifdef MHA_STATIC_PLUGINS
        MHA_CALLBACK_TEST_PREFIX(MHA_STATIC_MHAIOalsa_,IOInit);
        MHA_CALLBACK_TEST_PREFIX(MHA_STATIC_MHAIOalsa_,IOPrepare);
        MHA_CALLBACK_TEST_PREFIX(MHA_STATIC_MHAIOalsa_,IOStart);
        MHA_CALLBACK_TEST_PREFIX(MHA_STATIC_MHAIOalsa_,IOStop);
        MHA_CALLBACK_TEST_PREFIX(MHA_STATIC_MHAIOalsa_,IORelease);
        MHA_CALLBACK_TEST_PREFIX(MHA_STATIC_MHAIOalsa_,IOSetVar);
        MHA_CALLBACK_TEST_PREFIX(MHA_STATIC_MHAIOalsa_,IOStrError);
        MHA_CALLBACK_TEST_PREFIX(MHA_STATIC_MHAIOalsa_,IODestroy);
#else
        MHA_CALLBACK_TEST(IOInit);
        MHA_CALLBACK_TEST(IOPrepare);
        MHA_CALLBACK_TEST(IOStart);
        MHA_CALLBACK_TEST(IOStop);
        MHA_CALLBACK_TEST(IORelease);
        MHA_CALLBACK_TEST(IOSetVar);
        MHA_CALLBACK_TEST(IOStrError);
        MHA_CALLBACK_TEST(IODestroy);
#endif
    }
}

/*
 * Local Variables:
 * compile-command: "make -C .."
 * c-basic-offset: 4
 * End:
 */
