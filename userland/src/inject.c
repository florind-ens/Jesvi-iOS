/*
 * libredwood.dylib: code of ours inside stock iOS programs.
 *
 * launchd starts the jobs named in INJECT (see build.sh / mkjobs.py) with
 * DYLD_INSERT_LIBRARIES pointing here; dyld honours that because the kernel's AMFI stand-in
 * says so. What is done depends on the program:
 *
 *   backboardd   the window server (CoreAnimation in QuartzCore). There is no GPU, so the
 *                render server must use CoreAnimation's own software rasterizer, and we want to
 *                see why a frame is or is not drawn. The C++ objects are reached by replacing
 *                entries of their virtual tables.
 *                It is also where input enters the system: backboardd is the HID event server,
 *                and without Apple's multitouch driver it has no touch screen. We give it one:
 *                a "virtual" HID service that turns the samples of /dev/redwood-touch into the
 *                events that driver would have sent.
 *
 *                And it does not wait five seconds for an ambient light sensor.
 *
 *   containermanagerd (both of them)
 *                They ask the user manager for the "personas" of the user, of which this
 *                system has none, twenty times a second apart before they give up -- and
 *                everything that needs a container (the window server, for one) waits with
 *                them. Told that personas are not supported, they do not ask.
 *
 * Addresses of things inside the dyld shared cache are those of iOS 16.5 (20F66) for iPhone10,3;
 * every one is checked against what is expected to be there before it is touched.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <notify.h>
#include "../../tools/aod/state.h"
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <signal.h>
#include <sys/ucontext.h>
#include "m2m.h"
#include <unistd.h>

#include "redwood_gl.h"
#include "redwood_input.h"

/* the S20's sensors (src/inject_sensors.c): /dev/redwood-sensors into HID services */
void redwood_sensors_early(void);
void redwood_sensors_client(void *client);

/* locationd: the software compass instead of the motion coprocessor's (src/inject_location.c) */
void redwood_location_fixes(void);
/* apps: CoreMotion asks locationd for device motion instead of the SPU (src/inject_location.c) */
void redwood_coremotion_fixes(void);

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */
#define REDWOOD_GL "/redwood/lib/libredwood-gl.dylib"

static uintptr_t slide;

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

/* Replace one entry of a virtual table (unslid address `slot`) that must now hold `expected`. */
static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;
	void *original;

	if (*entry != expected + slide) {
		say("redwood: %s: found %#lx, expected %#lx; left alone\n", what, *entry - slide, expected);
		return NULL;
	}
	/* the tables are in read-only memory shared by every process: get a private writable copy of the page */
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("redwood: %s: cannot make the table writable (%d)\n", what, kr);
		return NULL;
	}
	original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

/*
 * 120 Hz in apps (A, 2026-11-14; boot-arg app_fps=0 leaves Apple's). QuartzCore holds an app on a phone to 60 frames a
 * second unless its Info.plist has CADisableMinimumFrameDurationOnPhone (the ProMotion opt-in) -- so Settings' scrolling
 * ran at 60 on the 120 Hz panel while SpringBoard ran at 120. The main bundle's info dictionary is a mutable one here
 * (__NSDictionaryM, checked on the phone for Preferences and MobileSafari): the key is set in it before QuartzCore asks.
 */
static void
app_fps_unlock(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *at;
	CFBundleRef bundle;
	CFDictionaryRef info;
	CFStringRef key = CFSTR("CADisableMinimumFrameDurationOnPhone");

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && (at = strstr(arguments, "app_fps=0")) != NULL &&
	    (at == arguments || at[-1] == ' ')) {
		return;
	}
	if ((bundle = CFBundleGetMainBundle()) == NULL || (info = CFBundleGetInfoDictionary(bundle)) == NULL ||
	    CFDictionaryGetValue(info, key) != NULL) {
		return;
	}
	if (strcmp(object_getClassName((id)info), "__NSDictionaryM") != 0) {
		say("redwood: %s: info dictionary is a %s: frame rate left at 60\n", getprogname(), object_getClassName((id)info));
		return;
	}
	CFDictionarySetValue((CFMutableDictionaryRef)info, key, kCFBooleanTrue);
}

/* ---- backboardd: CA::WindowServer ------------------------------------------------------------ */

#define VT_APPLE_CLCD_DISPLAY   0x1d5b44520UL   /* vtable for CA::WindowServer::AppleCLCDDisplay */
#define VT_EAGL_SERVER          0x1d5b45c58UL   /* vtable for CA::WindowServer::EAGLServer */
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))

#define DISPLAY_FLAGS(display)  (*(uint64_t *)((char *)(display) + 0x9f2))
#define DISPLAY_B233(display)   (*(uint8_t *)((char *)(display) + 0x233))

static int (*orig_is_ready)(void *display);
static int (*orig_ignore_update_p)(void *display, void *update);
static uintptr_t (*orig_begin_update)(void *display, void *update);
static uintptr_t (*orig_finish_update)(void *display, void *update, unsigned flags);
static void *(*orig_renderer)(void *server);
static uintptr_t (*orig_render_update)(void *server, void *update, unsigned *flags);

static unsigned calls_ready, calls_ignore, calls_begin, calls_finish, calls_render;
static int last_ready = -1, last_ignore = -1;

static int
my_is_ready(void *display)
{
	int ready = orig_is_ready(display);

	if (ready != last_ready || calls_ready < 3) {
		say("redwood: is_ready -> %d (call %u, flags %#llx, b233 %#x)\n", ready, calls_ready,
		    (unsigned long long)DISPLAY_FLAGS(display), DISPLAY_B233(display));
		last_ready = ready;
	}
	calls_ready++;
	return ready;
}

static int
my_ignore_update_p(void *display, void *update)
{
	int ignore = orig_ignore_update_p(display, update) & 1;

	if (ignore != last_ignore || calls_ignore < 3) {
		uint64_t *q = (uint64_t *)((char *)display + 0x220);

		say("redwood: ignore_update_p -> %d (call %u, flags %#llx, update flags %#x)\n", ignore, calls_ignore,
		    (unsigned long long)DISPLAY_FLAGS(display), *(uint32_t *)((char *)update + 0xf0));
		say("redwood:   display +0x220: %#llx %#llx %#llx %#llx %#llx %#llx\n", (unsigned long long)q[0],
		    (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
		    (unsigned long long)q[5]);
		last_ignore = ignore;
	}
	calls_ignore++;
	return ignore;
}

static uintptr_t
my_begin_update(void *display, void *update)
{
	uintptr_t r = orig_begin_update(display, update);

	if (calls_begin++ < 6) {
		say("redwood: begin_update -> %#lx (flags %#llx)\n", r, (unsigned long long)DISPLAY_FLAGS(display));
	}
	return r;
}

static uintptr_t
my_finish_update(void *display, void *update, unsigned flags)
{
	uintptr_t r = orig_finish_update(display, update, flags);

	if (calls_finish++ < 6) {
		say("redwood: finish_update(%#x) -> %#lx\n", flags, r);
	}
	return r;
}

/*
 * Every frame the server asks for its renderer, and while there is none it tries again to make a
 * Metal and then an OpenGL ES context, which costs a lot and cannot succeed here. One try is enough:
 * without a renderer the server draws with CA::WindowServer::Server::sw_renderer().
 */
static void *
my_renderer(void *server)
{
	static int failed, said;
	void *renderer;

	if (failed) {
		return NULL;
	}
	renderer = orig_renderer(server);
	if (renderer == NULL) {
		failed = 1;
		say("redwood: no accelerated renderer; the software one will draw\n");
	} else if (!said) {
		said = 1;
		say("redwood: the server has an accelerated renderer (%p)\n", renderer);
	}
	return renderer;
}

static uintptr_t
my_render_update(void *server, void *update, unsigned *flags)
{
	uintptr_t r = orig_render_update(server, update, flags);

	if (calls_render++ < 6) {
		say("redwood: render_update -> %#lx (flags %#x)\n", r, flags ? *flags : 0);
	}
	return r;
}

/*
 * CoreAnimation draws a layer's pixels with one of ninety "functions" (a fragment shader each: an
 * image as it is, an image through a colour matrix, a blur of so many samples, ...), and asks
 * its renderer which of them it has. Its OpenGL ES renderer has not half of them (the Metal one
 * has all). Which ones are asked for and missing is worth knowing: said once each.
 * (The last of the ninety, "cst", is not asked about: the OpenGL ES renderer draws it with no
 * program at all. The lock screen's wallpaper goes that way; see plain_draw_begin() in eagl.c.)
 */
#define VT_GLES_CONTEXT         0x1d5b3b540UL   /* vtable for CA::OGL::GLESContext */

static int gl_loaded;                           /* CoreAnimation draws with OpenGL ES (opengl_es() below) */
static void (*gl_function_refused)(unsigned function);  /* our OpenGL ES library keeps count (eagl.c, the census) */
static int (*orig_function_supported)(void *context);

/*
 * Boot-arg glyes=N[,N...]: the renderer is made to answer that it has those functions after all.
 * It has no shader for them, so CoreAnimation draws them with no program -- which is the way the
 * functions it never asks about are drawn, and which our OpenGL ES library stands in for
 * (eagl.c, plain_draw_begin()); without this, what needs such a function is not drawn at all.
 * For finding out what a missing function is for: with it the draw is made, its numbers arrive
 * (function_uniform below), and the picture says whether the thing was that function's.
 */
/*
 * Saying yes to a function the renderer has no shader for is not enough and not safe. Told yes for
 * "sb3" (40) -- the four samples of a shadow's blur, which our OpenGL ES library has a stand-in for
 * (eagl.c, blur4_fragment) -- CoreAnimation takes the way of one it has a shader for, finds none,
 * and the window server dies; it came back every half a minute, with SpringBoard after it, and the
 * stand-in was never reached: a function it asks about and is told yes to is not one it draws with
 * no program. What is needed is to hand it a program where it looks for one, which is another
 * entry of the same table. Until then it is told the truth, and what needs that function is not
 * drawn -- the shadow under a card of the switcher of running applications.
 */
/*
 * Where the window server died. Its crash reports never arrive here -- the kernel says "Failed to
 * send exception EXC_CORPSE_NOTIFY" and that is the end of it -- so a SIGSEGV in CoreAnimation has
 * been a silent restart every half a minute with nothing to go on. This turns one into a line: the
 * address it touched and where it was, both as they would be in the shared cache as built, which
 * "ipsw dyld a2s" turns into a name. Then the signal is let through to kill the process as before.
 */
static void
say_the_fault(int signal_number, siginfo_t *info, void *context_in)
{
	ucontext_t *context = context_in;
	uintptr_t pc = 0, lr = 0;

	if (context != NULL && context->uc_mcontext != NULL) {
		pc = (uintptr_t)context->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)context->uc_mcontext->__ss.__lr;
	}
	/*
	 * And who called, by walking the frame pointers: on arm64 each frame holds the previous one
	 * at [fp] and its return address at [fp + 8]. The crash itself is usually in a library
	 * function -- strdup of a null name, say -- and the frame that matters is two or three up.
	 */
	char frames[8 * 20 + 1] = "";
	size_t used = 0;
	uintptr_t fp = context != NULL && context->uc_mcontext != NULL ? (uintptr_t)context->uc_mcontext->__ss.__fp : 0;

	for (unsigned i = 0; i < 8 && fp != 0 && (fp & 7) == 0; i++) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		used += (size_t)snprintf(frames + used, sizeof(frames) - used, " %#lx", ret - slide);
		fp = next > fp ? next : 0;      /* the chain only ever goes up the stack */
	}
	say("redwood: signal %d at %p, pc %#lx, lr %#lx, called from%s (unslid)\n", signal_number,
	    info != NULL ? info->si_addr : NULL, pc - slide, lr - slide, frames);
	/* ... and for code outside the shared cache (Mesa, our own libraries), the image and the offset in it */
	{
		uintptr_t where[2] = { pc, lr };

		for (unsigned i = 0; i < 2; i++) {
			Dl_info d;

			if (dladdr((const void *)where[i], &d) != 0 && d.dli_fname != NULL) {
				say("redwood:   %s = %s+%#lx (%s)\n", i == 0 ? "pc" : "lr", d.dli_fname,
				    where[i] - (uintptr_t)d.dli_fbase, d.dli_sname != NULL ? d.dli_sname : "?");
			}
		}
	}
	/* a Metal client's crash is mali2metal's evidence too (m2m.h): where it was, in the channel; the
	 * kernel's own record ("F CRASH ... ended by signal") follows when the process is gone */
	if (dlopen("/redwood/lib/RedwoodMetal.bundle/RedwoodMetal", RTLD_LAZY | RTLD_NOLOAD) != NULL) {
		m2m_crash_record(signal_number, info, context_in);
	}
	signal(signal_number, SIG_DFL);
	raise(signal_number);
}

static void
watch_for_faults(void)
{
	struct sigaction action;

	memset(&action, 0, sizeof(action));
	action.sa_sigaction = say_the_fault;
	action.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	/* An Objective-C exception that nobody catches ends in abort(), not in a fault, and a program
	   that dies that way says nothing at all here -- a run that restarted a daemon 31 times was
	   silent until these three were watched as well. */
	sigaction(SIGABRT, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGTRAP, &action, NULL);
}

/*
 * CoreAnimation's OpenGL ES renderer keeps the source of one fragment shader per function in a
 * table of its own -- unslid 0x1d5b54790, indexed by the function's number -- and the functions it
 * has no shader for are null entries there. That is the whole of "the renderer has no function
 * 40": GLContext::create_shader takes the source from that table, and function_supported answers
 * from the same place. Made to answer yes without the entry, create_shader hands the null to
 * strdup and the window server dies in strlen, which is what glyes=40 did for a whole afternoon.
 *
 * So the way to give the renderer a function is to give it a source. "sb3" (40) is the single
 * pass of a blur -- GaussianBlurFilter::render -> Context::blur_surface ->
 * BlurState::single_pass_blur -- the one that lays the shadow under a card of the switcher of
 * running applications. It is given the same four places as "ds4" (26) and has no weights of its
 * own, so this is ds4's own shader with the weights taken out, in the dialect the others are
 * written in (sampler2DRect, varying, gl_FragData -- the preamble is added by the renderer).
 *
 * Where this stands. With the entry filled the window server no longer dies: thirty-odd crashes a
 * run become none, with glyes=40 as well, and the function really is drawn -- the renderer rewrites
 * our source into its own dialect (sampler2DRect becomes sampler2D) and compiles it, and the
 * picture changes by a level or two across the whole screen where before it did not change at all.
 *
 * What it does not do is bring back a shadow, and the reason is that none was missing. This
 * function was taken up because a note here said the shadow under a card of the switcher was not
 * drawn; that note was reasoning from "the function is refused", not an observation. Against the
 * same frame drawn by CoreAnimation's software renderer -- which draws everything correctly, only
 * slowly -- the edge of a card is the same to the level: 18, 17, 17, then the card. There is no
 * soft falloff there in either, so there is nothing of that kind to restore.
 *
 * Its effect is nil for a second reason worth writing down: the four places reach the shader as
 * varyings that a vertex shader computes from "uniform highp vec2 offset[4]", and the two groups
 * of four numbers function_uniform delivers for it are of the order of 5e-19 -- zero, for a
 * blur. CoreAnimation asks for the single-pass blur exactly when the radius is too small to need
 * the multi-pass one, so the four samples coincide and the pass copies what it was given.
 */
#define CA_SHADER_TABLE         0x1d5b54790UL

static const char shadow_blur_source[] =
    "uniform lowp sampler2DRect texture0;\n"
    "varying highp vec2 texcoord0, texcoord1, texcoord2, texcoord3;\n"
    "void main () {\n"
    "  lowp vec4 q0, q1, q2, q3;\n"
    "  q0 = texture2DRect(texture0, texcoord0);\n"
    "  q1 = texture2DRect(texture0, texcoord1);\n"
    "  q2 = texture2DRect(texture0, texcoord2);\n"
    "  q3 = texture2DRect(texture0, texcoord3);\n"
    "  gl_FragData[0] = (q0 + q1 + q2 + q3) * 0.25;\n"
    "}\n";

static void
give_the_renderer_a_shader(unsigned function, const char *source)
{
	uintptr_t *entry = (uintptr_t *)(CA_SHADER_TABLE + slide + 8 * (uintptr_t)function);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);

	if (*entry != 0) {
		say("redwood: CoreAnimation's function %u has a shader of its own; left alone\n", function);
		return;
	}
	/* the table is read-only memory shared by every process: a private writable copy of the page */
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("redwood: CoreAnimation's function %u: cannot make the table of shaders writable\n", function);
		return;
	}
	*entry = (uintptr_t)source;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say("redwood: CoreAnimation's function %u (\"sb3\") is given a shader of ours\n", function);
}

static uint8_t say_yes[90];
static int compile_shaders_said;                /* boot-arg glcompile=1: write down every shader source */

static void
functions_said_yes(const char *arguments)
{
	static const char names[] = REDWOOD_CA_FUNCTIONS;
	const char *argument = strstr(arguments, "glno=");

	/* glno=N[,N...]: and the other way about, for seeing what a function of ours stands in for */
	for (argument = argument != NULL ? argument + 5 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 0;
			say("redwood: the renderer will not answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
	argument = strstr(arguments, "glyes=");
	for (argument = argument != NULL ? argument + 6 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 1;
			say("redwood: the renderer will answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
}

/*
 * CA::OGL::Context::compile_shader(const char *) -- slot 0x060 of the same table. The OpenGL ES
 * renderer does not carry its shaders ready-made: it assembles the text of each from a preamble
 * (GLESContext::shader_preamble, slot 0x400) and pieces chosen by what the draw needs, and
 * compiles it here. That makes this the place where it looks for a program, and therefore the
 * place where one can be handed to it for a function it has no pieces for ("sb3", 40: the four
 * samples of a shadow's blur, missing under the cards of the switcher). This writes down what it
 * is asked to compile, so that a run with glyes=40 says whether a source is assembled at all
 * before the window server dies, and what it looks like if so.
 */
static uintptr_t (*orig_compile_shader)(void *context, const char *source);

static uintptr_t
my_compile_shader(void *context, const char *source)
{
	static unsigned told, seen;

	/* that it is called at all is worth one line, because a renderer that compiles nothing here
	   would mean the text is assembled and compiled somewhere this table does not reach */
	if (seen++ == 0) {
		say("redwood: CoreAnimation compiles its shaders through the table (the first of them, %zu characters)\n",
		    source != NULL ? strlen(source) : 0);
	}
	if (compile_shaders_said && told < 24) {
		told++;
		say("redwood: CoreAnimation compiles a shader, %zu characters:\n", source != NULL ? strlen(source) : 0);
		for (size_t at = 0, length = source != NULL ? strlen(source) : 0; at < length; at += 700) {
			say("redwood:  %.700s\n", source + at);
		}
	}
	return orig_compile_shader(context, source);
}

static int
my_function_supported(void *context)
{
	static const char names[] = REDWOOD_CA_FUNCTIONS;
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	if (!supported && function < 90 && say_yes[function] && gl_loaded) {
		if (!said[function]) {
			said[function] = 1;
			say("redwood: CoreAnimation's function %u (\"%.3s\"): the renderer is made to say it has it\n",
			    function, names + 4 * function);
		}
		return 1;
	}
	if (!supported && gl_function_refused != NULL) {
		gl_function_refused(function);
	}
	if (!supported && !said[function]) {
		said[function] = 1;
		say("redwood: CoreAnimation's OpenGL ES renderer has no function %u (\"%.3s\"): what needs it is not drawn\n",
		    function, function < 90 ? names + 4 * function : "?");
	}
	return supported;
}

/*
 * A function that takes numbers besides its textures (a colour matrix, say) is given them through
 * GLContext::function_uniform(), which hands them to the function's shader. The functions the
 * OpenGL ES renderer has no shader for are drawn all the same, with no program, and their numbers
 * go nowhere. Our OpenGL ES library draws some of those with programs of its own (eagl.c,
 * plain_draw_begin()): it is told the numbers here, and with them the context, in which it
 * finds which function a draw is.
 */
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	/*
	 * Who is calling. Told yes for a function it has no shader for (glyes=40), CoreAnimation gets
	 * this far -- it hands the function its numbers -- and then dies in whatever comes next, which
	 * is where it takes the program for the function out of a table of its own. These addresses,
	 * unslid, name that caller for "ipsw dyld a2s", and it is the only thread to pull: nothing is
	 * ever compiled for the function (no shader arrives at our library), and the compiler is not
	 * reached through the renderer's table either.
	 */
	if (say_yes[function < 90 ? function : 0]) {
		static uint8_t told[90];

		if (function < 90 && !told[function]) {
			told[function] = 1;
			say("redwood: function %u takes its numbers from %#lx %#lx %#lx\n", function,
			    (uintptr_t)__builtin_return_address(0) - slide,
			    (uintptr_t)__builtin_return_address(1) - slide,
			    (uintptr_t)__builtin_return_address(2) - slide);
		}
	}
	if (gl_function_values != NULL) {
		gl_function_values(context, function, index, components, count, values);
	}
	orig_function_uniform(context, index, components, count, values);
}

/* ---- backboardd: the window server stays on OpenGL ES ------------------------------------------ */

/*
 * With the Metal properties on the accelerator service (boot-arg metal=1) MTLCreateSystemDefaultDevice()
 * answers in every process, and the window server is the first to ask. Its road to Metal has no fork
 * in it: CA::WindowServer::EAGLServer's constructor (0x1883d1544) calls renderer() (0x1882e2548) with a
 * direct branch -- past the virtual table, so my_renderer() above never sees that first call -- and
 * renderer() calls CAMetalContextCreate() (0x18837b718), which is nothing but a dispatch_once around
 * MTLCreateSystemDefaultDevice(). A device that is not nil goes straight into
 * CA::OGL::new_metal_context() (0x18847efcc), where the renderer asks for its shaders:
 *
 *	quartzcore_bundle = [NSBundle bundleWithIdentifier:@"com.apple.QuartzCore"];
 *	assert(quartzcore_bundle != nil);				ogl-metal.mm:3305
 *	metallib_url = [quartzcore_bundle URLForResource:@"default" withExtension:@"metallib"];
 *	assert(metallib_url != nil);					ogl-metal.mm:3308 -- here
 *
 * The bundle is found; the resource is not, because QuartzCore.framework/default.metallib is not in
 * this image (ios165/select-system.py drops every .metallib under the framework directories). That is
 * fourteen aborts in one boot with launchd restarting the server after each -- logs/135751-run.log --
 * and the window server is the one process that must not crash-loop: nothing is drawn at all while it
 * is down. The road that works here is the other one: renderer() falls back to
 * [EAGLContext initWithAPI:3] and CA::OGL::GLESContext when the device is nil, and behind EAGLContext
 * is our own OpenGL ES (userland/src/eagl.c, Mesa off-screen).
 *
 * So the device is taken out of this process before CoreAnimation can ask for it. Metal keeps every
 * device it has made in one static NSMutableArray, and MTLCreateSystemDefaultDevice() is no more than
 * "if that array holds exactly one object, return it" (its block, 0x181a3442c): an empty array answers
 * nil without a single instruction of Metal's being touched. The array is built on first use, so it
 * has to be asked for first -- and that creates the device object, which is exactly what
 * CoreAnimation's next instruction would have done anyway, so it costs this process nothing it was not
 * already paying. The device is retained and never released on purpose: what our driver's -dealloc
 * would do to a GPU this same process is drawing on through Mesa is not measured.
 *
 * Boot-arg camtl=1 leaves the device where it is, for the boot that means to put CoreAnimation on the
 * Metal road deliberately -- which needs QuartzCore's default.metallib in the image first, or this
 * same assertion comes back.
 */
#define MTL_DEVICE_ARRAY        0x1e1efe9a0UL   /* Metal's static NSMutableArray *_deviceArray */
#define CA_DETECT_DISPLAYS      0x1884da264UL   /* -[CAWindowServer _detectDisplays] */

extern id objc_retain(id object);

static void (*orig_detect_displays)(id server, SEL selector);

static void
keep_metal_from_core_animation(void)
{
	unsigned long (*ask)(id, SEL) = (unsigned long (*)(id, SEL))objc_msgSend;
	void (*tell)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
	id (*create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	id *slot = (id *)(MTL_DEVICE_ARRAY + slide);
	id device, array;
	unsigned long held;

	if (create == NULL) {
		say("redwood: metal: this process has no MTLCreateSystemDefaultDevice; nothing to keep\n");
		return;
	}
	if ((device = create()) == NULL) {
		say("redwood: metal: no device in this process; CoreAnimation keeps OpenGL ES by itself\n");
		return;
	}
	if ((array = *slot) == NULL) {
		say("redwood: metal: a device, but nothing at %#lx; the device list is NOT emptied\n",
		    MTL_DEVICE_ARRAY);
		return;
	}
	if (!((BOOL (*)(id, SEL, Class))objc_msgSend)(array, sel_registerName("isKindOfClass:"),
	    objc_getClass("NSMutableArray"))) {
		say("redwood: metal: %#lx holds a %s, not Metal's device array; left alone\n", MTL_DEVICE_ARRAY,
		    object_getClassName(array));
		return;
	}
	held = ask(array, sel_registerName("count"));
	objc_retain(device);
	tell(array, sel_registerName("removeAllObjects"));
	say("redwood: metal: %s taken out of the window server (%lu in the list, %lu now); "
	    "MTLCreateSystemDefaultDevice() = %s\n", object_getClassName(device), held,
	    ask(array, sel_registerName("count")), create() != NULL ? "A DEVICE STILL" : "nil");
}

/*
 * -[CAWindowServer _detectDisplays] is the caller of CA::WindowServer::AppleDisplay::new_server(),
 * which builds the EAGLServer whose constructor asks for the device: the last Objective-C method on
 * the way in, and the only hook on this path that does not mean writing to Apple's code.
 */
static void
my_detect_displays(id server, SEL selector)
{
	static int once;

	if (!once) {
		once = 1;
		keep_metal_from_core_animation();
	}
	orig_detect_displays(server, selector);
}

static void
window_server_keeps_opengl_es(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class cls;
	Method method;
	IMP original;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "camtl=1") != NULL) {
		say("redwood: camtl=1: CoreAnimation may have the Metal device (it needs "
		    "QuartzCore.framework/default.metallib in the image)\n");
		return;
	}
	cls = objc_getClass("CAWindowServer");
	method = cls ? class_getInstanceMethod(cls, sel_registerName("_detectDisplays")) : NULL;
	original = method ? method_getImplementation(method) : NULL;
	if (original == NULL || (uintptr_t)original != CA_DETECT_DISPLAYS + slide) {
		say("redwood: -[CAWindowServer _detectDisplays]: found %#lx, not what was expected; left alone, "
		    "and CoreAnimation may take the Metal road\n", original ? (uintptr_t)original - slide : 0);
		return;
	}
	orig_detect_displays = (void (*)(id, SEL))original;
	method_setImplementation(method, (IMP)my_detect_displays);
}

/*
 * The lock screen and Auto-Lock never timed out (B, 2026-11-07). SpringBoard's idle timer is an AttentionAwareness
 * client; its server runs here in backboardd and lets a connection in only if -[NSXPCConnection
 * valueForEntitlement:@"com.apple.private.attentionawareness"] answers. Here that lookup failed ("Error getting
 * value for entitlement ... Code=3 No such process": the audit token it holds no longer matches), the client was
 * refused, SpringBoard got a lost-attention event with no tag ("attention client lost event tag is not a number")
 * and never dimmed. When that one lookup comes back empty, the answer is yes (SpringBoard has the entitlement).
 * Boot-arg aw_ent=0 leaves the lookup alone.
 */
static id (*orig_value_for_entitlement)(id connection, SEL selector, CFStringRef entitlement);

static id
my_value_for_entitlement(id connection, SEL selector, CFStringRef entitlement)
{
	id answer = orig_value_for_entitlement(connection, selector, entitlement);

	if (answer == NULL && entitlement != NULL &&
	    CFEqual(entitlement, CFSTR("com.apple.private.attentionawareness"))) {
		static int told;
		int pid = ((int (*)(id, SEL))objc_msgSend)(connection, sel_registerName("processIdentifier"));

		if (told++ < 5) {
			say("redwood: attention: entitlement lookup for pid %d came back empty: allowed (the idle timer)\n", pid);
		}
		return (id)kCFBooleanTrue;
	}
	return answer;
}

/* CBABModuleiOS calls shouldMitigateHarmony: even when its auto-brightness
 * controller (_AABC) could not be constructed. Guard that null controller;
 * this is not a True Tone implementation or a missing colour-sensor object. */
#define CB_MITIGATE_HARMONY     0x1af03a028UL
#define CB_AABC_IVAR_OFFSET  0x1ddda5140UL
static BOOL (*orig_mitigate_harmony)(id self, SEL selector, id arg);

static BOOL
my_mitigate_harmony(id self, SEL selector, id arg)
{
	int32_t offset = *(const int32_t *)(CB_AABC_IVAR_OFFSET + slide);

	if (self == NULL || *(void * const *)((const char *)self + offset) == NULL) {
		static int told;

		if (told++ < 3) {
			say("redwood: brightness: -shouldMitigateHarmony: with no auto-brightness controller: NO\n");
		}
		return NO;
	}
	return orig_mitigate_harmony(self, selector, arg);
}

/* No True Tone: the phone has no front colour sensor, so CoreBrightness's colour module is left stock and
 * Settings does not offer the option. (The earlier toggle only switched a fixed DQE warmth; the kernel's
 * fb.warm / kern.redwood.display_warmth remain for testing.) */

/* Installed from the sensors thread right before the light service is made (not at start-up: walking every class
 * there hung backboardd); only CoreBrightness's own classes are looked at (objc_copyClassNamesForImage). */
static void brightness_registry_fix(void);
void redwood_brightness_guard(void);
void
redwood_brightness_guard(void)
{
	static const char *image = "/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness";
	SEL sel = sel_registerName("shouldMitigateHarmony:");
	unsigned count = 0;
	const char **names;

	if (orig_mitigate_harmony != NULL) {
		return;
	}
	brightness_registry_fix();
	names = objc_copyClassNamesForImage(image, &count);
	for (unsigned i = 0; names != NULL && i < count; i++) {
		Class cls = objc_getClass(names[i]);
		Method method = cls ? class_getInstanceMethod(cls, sel) : NULL;

		if (method != NULL && (uintptr_t)method_getImplementation(method) == CB_MITIGATE_HARMONY + slide) {
			orig_mitigate_harmony = (BOOL (*)(id, SEL, id))method_getImplementation(method);
			method_setImplementation(method, (IMP)my_mitigate_harmony);
			say("redwood: brightness: -[%s shouldMitigateHarmony:] guarded\n", names[i]);
			break;
		}
	}
	say("redwood: brightness: controller null guard %s (%u CoreBrightness classes)\n",
	    orig_mitigate_harmony ? "on" : "NOT FOUND", count);
	free(names);
}

static void
attention_fixes(const char *arguments)
{
	Class cls = objc_getClass("NSXPCConnection");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("valueForEntitlement:")) : NULL;

	if (arguments != NULL && strstr(arguments, "aw_ent=0") != NULL) {
		return;
	}
	if (method == NULL) {
		say("redwood: attention: -[NSXPCConnection valueForEntitlement:] not found; idle timer left as it is\n");
		return;
	}
	orig_value_for_entitlement = (id (*)(id, SEL, CFStringRef))method_getImplementation(method);
	method_setImplementation(method, (IMP)my_value_for_entitlement);
}

/*
 * Apps that keep the screen awake (UIApplication idleTimerDisabled: a video, a game, navigation). The idle timer
 * further down acts where SpringBoard's own has not, so it must also know when SpringBoard wants no timeout at all. SpringBoard says so here: its idle timer
 * is the AttentionAwareness client "com.apple.springboard.GlobalBacklightIdleTimer", and when its idle policy comes
 * out Disabled (the scene in front set idleTimerDisabled, or the lock screen's own reasons) it SUSPENDs that client
 * and the server here drops it ("AW SHARED MEM: closing index 2 for client with pid 10"); when the policy comes
 * back the client is added again and reconfigured. (Seen 2026-12-10 with YouTube: "Scene ... is setting
 * idleTimerDisabled to: YES" -> "_setIdleTimerWithDescriptor: mode: Disabled" -> "attention client SUSPEND".)
 * So: that client present and valid = a timeout is wanted. Boot-arg idle_aw=0 leaves this out (always wanted).
 */
#define SB_IDLE_CLIENT CFSTR("com.apple.springboard.GlobalBacklightIdleTimer")
extern void objc_release(id object);
static pthread_mutex_t sb_idle_lock = PTHREAD_MUTEX_INITIALIZER;
static id sb_idle_client;               /* retained; NULL while SpringBoard has none */
static bool sb_idle_seen;               /* one was seen since backboardd started (before that: no opinion) */
static void (*orig_aw_add_client)(id scheduler, SEL selector, id client);
static void (*orig_aw_set_config)(id client, SEL selector, id config, BOOL reset, id reply);
static void (*orig_aw_invalidate)(id client, SEL selector);
static void (*orig_aw_invalidate_with)(id client, SEL selector, id handler);

static bool
is_sb_idle_client(id client)
{
	CFStringRef identifier = client != NULL ?
	    ((CFStringRef (*)(id, SEL))objc_msgSend)(client, sel_registerName("identifier")) : NULL;

	return identifier != NULL && CFGetTypeID(identifier) == CFStringGetTypeID() && CFEqual(identifier, SB_IDLE_CLIENT);
}

static void
sb_idle_client_is(id client, const char *why)
{
	id old;
	bool changed;

	pthread_mutex_lock(&sb_idle_lock);
	old = sb_idle_client;
	changed = (old == NULL) != (client == NULL);
	if (old != client) {
		sb_idle_client = client != NULL ? objc_retain(client) : NULL;
	} else {
		old = NULL;
	}
	sb_idle_seen = true;
	pthread_mutex_unlock(&sb_idle_lock);
	if (old != NULL) {
		objc_release(old);
	}
	if (changed) {
		say("redwood: idle timer: SpringBoard's idle timer %s (%s)\n", client != NULL ? "back: timeouts apply" :
		    "suspended: no timeout (something keeps the screen awake)", why);
	}
}

static void
my_aw_add_client(id scheduler, SEL selector, id client)
{
	orig_aw_add_client(scheduler, selector, client);
	if (is_sb_idle_client(client)) {
		sb_idle_client_is(client, "added");
	}
}

static void
my_aw_set_config(id client, SEL selector, id config, BOOL reset, id reply)
{
	orig_aw_set_config(client, selector, config, reset, reply);
	if (is_sb_idle_client(client)) {
		sb_idle_client_is(client, "configured");
	}
}

static void
sb_idle_client_gone(id client)
{
	bool ours;

	pthread_mutex_lock(&sb_idle_lock);
	ours = client != NULL && client == sb_idle_client;
	pthread_mutex_unlock(&sb_idle_lock);
	if (ours) {
		sb_idle_client_is(NULL, "invalidated");
	}
}

static void
my_aw_invalidate(id client, SEL selector)
{
	orig_aw_invalidate(client, selector);
	sb_idle_client_gone(client);
}

static void
my_aw_invalidate_with(id client, SEL selector, id handler)
{
	orig_aw_invalidate_with(client, selector, handler);
	sb_idle_client_gone(client);
}

/* 1: SpringBoard wants an idle timeout (or has not said); 0: it wants none right now */
static int
springboard_wants_timeout(void)
{
	int wants = 1;

	pthread_mutex_lock(&sb_idle_lock);
	if (sb_idle_seen) {
		wants = sb_idle_client != NULL &&
		    !((BOOL (*)(id, SEL))objc_msgSend)(sb_idle_client, sel_registerName("invalid"));
	}
	pthread_mutex_unlock(&sb_idle_lock);
	return wants;
}

/* the original is stored in *original BEFORE the method is replaced (the server's queue may call it at once) */
static bool
hook_instance(const char *class_name, const char *selector, IMP replacement, const char *types, void *original)
{
	Class cls = objc_getClass(class_name);
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;
	const char *have = method ? method_getTypeEncoding(method) : NULL;

	if (method == NULL || have == NULL || strcmp(have, types) != 0) {
		say("redwood: idle timer: -[%s %s] %s%s; not followed\n", class_name, selector,
		    method ? "has types " : "not found", have ? have : "");
		return false;
	}
	*(IMP *)original = method_getImplementation(method);
	method_setImplementation(method, replacement);
	return true;
}

/* (from the idle thread until it works: AttentionAwareness's classes may not be there at start-up) */
static bool
follow_springboard_idle_timer(void)
{
	static bool installed;
	bool add, config, invalidate, invalidate_with;

	if (installed || objc_getClass("AWRemoteClient") == NULL || objc_getClass("AWScheduler") == NULL) {
		return installed;
	}
	installed = true;
	/* the types as in 20F66 (v void, @ id, B BOOL, @? block); a different shape is left alone */
	add = hook_instance("AWScheduler", "addClient:", (IMP)my_aw_add_client, "v24@0:8@16", &orig_aw_add_client);
	config = hook_instance("AWRemoteClient", "setClientConfig:shouldReset:reply:", (IMP)my_aw_set_config,
	    "v36@0:8@16B24@?28", &orig_aw_set_config);
	invalidate = hook_instance("AWRemoteClient", "invalidate", (IMP)my_aw_invalidate, "v16@0:8", &orig_aw_invalidate);
	invalidate_with = hook_instance("AWRemoteClient", "invalidateWithHandler:", (IMP)my_aw_invalidate_with,
	    "v24@0:8@?16", &orig_aw_invalidate_with);
	say("redwood: idle timer: following SpringBoard's idle timer client (add %d, config %d, invalidate %d/%d)\n",
	    add, config, invalidate, invalidate_with);
	return true;
}

static void
window_server_fixes(void)
{
	window_server_keeps_opengl_es();
	orig_is_ready = replace_virtual("is_ready", VSLOT(VT_APPLE_CLCD_DISPLAY, 0xb0), 0x1882f0908UL, my_is_ready);
	orig_ignore_update_p = replace_virtual("ignore_update_p", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x138), 0x1882e0c90UL,
	    my_ignore_update_p);
	orig_begin_update = replace_virtual("begin_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x170), 0x1882ddda4UL,
	    my_begin_update);
	orig_finish_update = replace_virtual("finish_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x178), 0x1882c8568UL,
	    my_finish_update);
	orig_renderer = replace_virtual("renderer", VSLOT(VT_EAGL_SERVER, 0x1a0), 0x1882e2548UL, my_renderer);
	orig_render_update = replace_virtual("render_update", VSLOT(VT_EAGL_SERVER, 0x178), 0x18835770cUL,
	    my_render_update);
	if (gl_loaded) {
		orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), 0x1884a9308UL,
		    my_function_supported);
		if (gl_function_values != NULL) {
			orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), 0x1884a9350UL,
			    my_function_uniform);
		}
		/* always, because the boot-args are read in another place than this and the order of the
		   two is not ours to rely on; the hook writes nothing unless glcompile=1 */
		orig_compile_shader = (uintptr_t (*)(void *, const char *))replace_virtual("compile_shader",
		    VSLOT(VT_GLES_CONTEXT, 0x060), 0x1883fc808UL, my_compile_shader);
		say("redwood: the shader compiler of CoreAnimation is %s\n", orig_compile_shader ? "watched" : "NOT watched");
		watch_for_faults();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
			    strstr(arguments, "glsb3=1") != NULL) {
				give_the_renderer_a_shader(40, shadow_blur_source);
			}
		}
	}
	say("redwood: window server hooks %s\n", orig_is_ready && orig_ignore_update_p && orig_begin_update &&
	    orig_finish_update && orig_renderer && orig_render_update ? "installed" : "INCOMPLETE");
}

/* ---- backboardd: no ambient light sensor ------------------------------------------------------------ */

/*
 * CoreBrightness (-[BLControl waitForALSArrival], called while the window server starts) waits
 * five seconds for the ambient light sensor to turn up among the HID services. There is none
 * and none will come: do not wait for that.
 *
 * Wait for something else instead, at this convenient point: our own touch screen service.
 * backboardd takes for its touch screen a service that is there when its touch processing
 * starts, a moment later; one that turns up afterwards it does not notice. (For as long as
 * the five seconds were waited here, ours was always in time by accident.)
 */
static dispatch_semaphore_t input_services_made;

static void
wait_for_als_arrival(__unused id self, __unused SEL selector)
{
	if (input_services_made != NULL &&
	    dispatch_semaphore_wait(input_services_made, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0) {
		say("redwood: input: no touch screen service after five seconds; going on without\n");
	}
}

__attribute__((unused)) static void
brightness_fixes(void)
{
	Class cls = objc_getClass("BLControl");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("waitForALSArrival")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1af043734UL + slide) {
		say("redwood: -[BLControl waitForALSArrival]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)wait_for_als_arrival);
}

/* Brightness telemetry on 20F66 assumes DisplayBrightness is a dictionary.
 * Our incomplete brightness pipeline can return NSNumber instead (observed at
 * slider zero). Skip that optional record rather than crash backboardd. This
 * does not change requested brightness or fabricate physical nits/calibration.
 */
struct brightness_tracked_state { bool dark, landscape, automatic, eco; };
static void (*original_brightness_commit)(id, SEL, int64_t, float, float, struct brightness_tracked_state);
static Ivar brightness_display_container, brightness_logging_queue;
static unsigned brightness_telemetry_skipped;

static void
brightness_commit_checked(id self, SEL selector, int64_t timestamp, float slider_value, float apce,
    struct brightness_tracked_state state)
{
    dispatch_queue_t queue = (dispatch_queue_t)object_getIvar(self, brightness_logging_queue);
    ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("retain"));
    dispatch_async(queue, ^{
        id container = object_getIvar(self, brightness_display_container);
        CFTypeRef info = (CFTypeRef)((id (*)(id, SEL, id))objc_msgSend)(container,
            sel_registerName("copyPropertyForKey:"), (id)CFSTR("DisplayBrightness"));
        bool valid = info == NULL || CFGetTypeID(info) == CFDictionaryGetTypeID();

        if (info != NULL) CFRelease(info);
        if (valid) {
            original_brightness_commit(self, selector, timestamp, slider_value, apce, state);
        } else if (++brightness_telemetry_skipped <= 8) {
            say("redwood: brightness: skipped commit telemetry with non-dictionary DisplayBrightness (slider %.3f)\n", slider_value);
        }
        ((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("release"));
    });
}

static void
brightness_telemetry_fixes(void)
{
    Class cls = objc_getClass("CBSliderCommitTelemetry");
    SEL selector = sel_registerName("logAfterUserBrightnessCommitWithTimestamp:slider:apce:andTrackedState:");
    Method method = cls ? class_getInstanceMethod(cls, selector) : NULL;
    IMP original = method ? method_getImplementation(method) : NULL;
    Ivar container = cls ? class_getInstanceVariable(cls, "_displayContainer") : NULL;
    Ivar queue = cls ? class_getInstanceVariable(cls, "_loggingQueue") : NULL;
    const char *encoding = method ? method_getTypeEncoding(method) : NULL;

    if ((uintptr_t)original != 0x1af037b64UL + slide || container == NULL ||
        ivar_getOffset(container) != 32 || queue == NULL || ivar_getOffset(queue) != 48 || encoding == NULL ||
        strcmp(encoding, "v36@0:8q16f24f28{TrackedState=BBBB}32") != 0) {
        say("redwood: brightness telemetry: unexpected implementation or ABI; left alone\n");
        return;
    }
    brightness_display_container = container;
    brightness_logging_queue = queue;
    original_brightness_commit = (void *)original;
    method_setImplementation(method, (IMP)brightness_commit_checked);
    say("redwood: brightness telemetry: checking metadata type before commit record\n");
}

/* ---- backboardd: the touch screen and the buttons ---------------------------------------------- */

/* IOKit's HID event system, the part that has no public header on iOS (prototypes checked against 20F66) */
typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

/* IOHIDVirtualServiceClientCallbacksV2 */
struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service, CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type, CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client, CFDictionaryRef attributes,
    const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t transducer, uint32_t index,
    uint32_t identity, uint32_t event_mask, uint32_t button_mask, double x, double y, double z, double tip_pressure,
    double barrel_pressure, double twist, Boolean range, Boolean touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t index, uint32_t identity,
    uint32_t event_mask, double x, double y, double z, double tip_pressure, double twist, Boolean range, Boolean touch,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef allocator, uint64_t time, uint32_t usage_page, uint32_t usage,
    Boolean down, uint32_t options);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);

#define HID_CLIENT_SIMPLE               4       /* a client that only sends */
#define HID_CLIENT_RATE_CONTROLLED      3       /* what IOHIDEventSystemClientCreate() makes */
#define HID_PAGE_DIGITIZER              0x0d
#define HID_USAGE_TOUCH_SCREEN          0x04
#define HID_PAGE_CONSUMER               0x0c
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_USAGE_POWER                 0x30    /* the lock button */
#define HID_USAGE_MENU                  0x40    /* the home button */
#define HID_USAGE_VOLUME_UP             0xe9
#define HID_USAGE_VOLUME_DOWN           0xea
#define DIGITIZER_HAND                  3       /* kIOHIDDigitizerTransducerTypeHand */
#define DIGITIZER_RANGE                 0x1     /* event mask: what has changed */
#define DIGITIZER_TOUCH                 0x2
#define DIGITIZER_POSITION              0x4
#define DIGITIZER_FROM_EDGE_TIP         0x800   /* not a change: this finger came in over an edge of the screen */
#define FIELD_IS_BUILT_IN               0x4
#define FIELD_DIGITIZER_DISPLAY_INTEGRATED 0xb0019

#define MAX_FINGERS     10

/*
 * A finger that lands this close to an edge of the screen (a fraction of the width or the height)
 * is said to have come in over that edge. Apple's touch controller tells that from the shape of
 * the contact and marks the finger's events; UIKit's screen edge recognizers (the swipe up that
 * leaves an application, the swipe back in a navigation stack, the pull down from the top) take
 * no touch that is not so marked, whatever its path. All we have is where the finger landed.
 */
#define EDGE_SIDE       (16.0 / 375)
#define EDGE_TOP        (16.0 / 812)
#define EDGE_BOTTOM     (34.0 / 812)    /* the strip below the applications' content, where the home bar is */

static struct {
	bool touching, edge;
	double x, y;
} fingers[MAX_FINGERS];

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

/* A service of ours (the callbacks' refcon): what it says of itself, and whether the event server has taken it. */
struct service {
	CFMutableDictionaryRef properties;
	volatile bool opened;
};

/* The properties of a service of ours; the event server asks for them one at a time. */
static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	static CFMutableSetRef asked;
	CFTypeRef value = CFDictionaryGetValue(((struct service *)refcon)->properties, key);

	if (asked == NULL) {
		asked = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (value == NULL && !CFSetContainsValue(asked, key) && CFSetGetCount(asked) < 40) {
		char name[96] = "?";

		CFSetAddValue(asked, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		say("redwood: input: the event server asks for property \"%s\", which we do not have\n", name);
	}
	return value ? CFRetain(value) : NULL;
}

/*
 * What the window server last asked of the touch screen ("TouchDetectionMode"), in the low
 * byte: 1 = report touches; TOUCH_MODE_WAKE while the display is off and a tap is to wake it
 * -- which Apple's multitouch controller then does on its own; TOUCH_MODE_OFF = nothing at
 * all. (Seen: 0xff and 0xfe during the boot, 0x1 with the display on, 0x1fe after the lock
 * button.)
 */
#define TOUCH_MODE_WAKE         0xfe
#define TOUCH_MODE_OFF          0xff
static volatile int touch_mode;
static volatile uint64_t last_input_at;  /* mach time of the last touch or button sample (the idle timer) */
static IOHIDServiceClientRef volatile idle_buttons;   /* the buttons' service, for the idle timer's lock press */

/* What the event server tells a service of ours: said once per name, to learn what there is. */
static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key,
    CFTypeRef value)
{
	static CFMutableSetRef told;
	char name[96] = "?", text[160] = "?";
	CFStringRef description;

	/* the last thing the event server does when it opens a service; see make_service() */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		((struct service *)refcon)->opened = true;
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("TouchDetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int mode = 0;

		CFNumberGetValue(value, kCFNumberIntType, &mode);
		if (mode != touch_mode) {
			say("redwood: input: touch detection mode %#x\n", mode);
		}
		touch_mode = mode;
	}
	if (told == NULL) {
		told = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (key != NULL && !CFSetContainsValue(told, key) && CFSetGetCount(told) < 24) {
		CFSetAddValue(told, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		description = value ? CFCopyDescription(value) : NULL;
		if (description != NULL) {
			CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
			CFRelease(description);
		}
		say("redwood: input: the event server sets \"%s\" = %s\n", name, text);
	}
	return true;
}

static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    __unused uint32_t type, __unused CFDictionaryRef property)
{
}

static const struct virtual_service_callbacks service_callbacks = {
	.version = 2, .notification = service_notification, .setProperty = service_set_property,
	.copyProperty = service_copy_property,
};

/*
 * A HID service of ours inside the event server: built in, with one usage.
 *
 * The event server is this very program, and it is still starting. A client that reaches it at
 * the wrong moment of that (backboardd's "HID system open ... start": the connection is made
 * and then replaced, "IOHIDEventSystemServer died. Reestablishing connection.") is left with a
 * service the server cannot talk to and never opens -- and a touch screen that backboardd waits
 * for in vain ("still waiting for a main screen digitizer"). When that moment comes depends on
 * how fast the machine is and on how many processors it has, so no fixed delay avoids it:
 * the service is made again until the server has opened it.
 */
/* CoreBrightness resolves an ALS HID registry ID to a real IOKit entry before
 * constructing _AABC. Virtual HID IDs have no such entry. This adapter changes
 * only CoreBrightness's verified import stub; HID property/event routing keeps
 * its original virtual ID. The framebuffer is a temporary metadata backing.
 */
extern CFNumberRef IOHIDServiceClientGetRegistryID(IOHIDServiceClientRef);
extern CFTypeRef IOHIDServiceClientCopyProperty(IOHIDServiceClientRef, CFStringRef);
static CFNumberRef als_backing_registry_id;
static CFNumberRef
brightness_als_registry_id(IOHIDServiceClientRef service)
{
    CFTypeRef product = IOHIDServiceClientCopyProperty(service, CFSTR("Product"));
    bool ours = product && CFGetTypeID(product) == CFStringGetTypeID() &&
        CFEqual(product, CFSTR("Redwood ambient light sensor"));
    if (product) CFRelease(product);
    if (ours && als_backing_registry_id) return als_backing_registry_id;
    return IOHIDServiceClientGetRegistryID(service);
}

static void
brightness_registry_fix(void)
{
    const uint32_t expected[] = { 0xb0ef5070, 0x912c5210, 0xd61f0200 };
    uint32_t *stub = (uint32_t *)(0x1afb35b38UL + slide);
    if (als_backing_registry_id) return;
    if (memcmp(stub, expected, sizeof(expected))) {
        say("redwood: ALS registry bridge: unexpected stub %08x %08x %08x\n", stub[0], stub[1], stub[2]); return;
    }
    io_service_t backing = IOServiceGetMatchingService(0, IOServiceNameMatching("RedwoodAmbientLightSensor"));
    /* Compatibility with older kernels while updating the bridge independently. */
    if (!backing) backing = IOServiceGetMatchingService(0, IOServiceMatching("IOMobileFramebuffer"));
    uint64_t id = 0;
    if (!backing || IORegistryEntryGetRegistryEntryID(backing, &id) != KERN_SUCCESS) {
        if (backing) IOObjectRelease(backing);
        say("redwood: ALS registry bridge: no backing service\n");
        return;
    }
    IOObjectRelease(backing);
    uintptr_t target = (uintptr_t)brightness_als_registry_id;
    int64_t pages = ((int64_t)(target & ~(uintptr_t)4095) -
        (int64_t)((uintptr_t)stub & ~(uintptr_t)4095)) / 4096;
    vm_address_t island = 0;
    if (pages < -1048576 || pages >= 1048576) {
        vm_address_t hint = 0x170000000UL; /* below the reserved shared-cache range */
        for (unsigned i = 0; i < 64; i++) {
            island = hint - (vm_address_t)i * 0x1000000;
            if (vm_allocate(mach_task_self(), &island, vm_page_size, 0 /* fixed, no overwrite */) == KERN_SUCCESS) break;
            island = 0;
        }
        if (!island) { say("redwood: ALS registry bridge: no nearby code island\n"); return; }
        uint32_t *code = (uint32_t *)island;
        code[0] = 0x58000050; /* ldr x16, literal at +8 */
        code[1] = 0xd61f0200;
        memcpy(code + 2, &target, sizeof(target));
        if (vm_protect(mach_task_self(), island, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) != KERN_SUCCESS) {
            vm_deallocate(mach_task_self(), island, vm_page_size); return;
        }
        target = island;
        pages = ((int64_t)(target & ~(uintptr_t)4095) - (int64_t)((uintptr_t)stub & ~(uintptr_t)4095)) / 4096;
        if (pages < -1048576 || pages >= 1048576) { vm_deallocate(mach_task_self(), island, vm_page_size); return; }
    }
    void (*invalidate)(void *, size_t) = dlsym(RTLD_DEFAULT, "sys_icache_invalidate");
    if (!invalidate) {
        if (island) vm_deallocate(mach_task_self(), island, vm_page_size);
        say("redwood: ALS registry bridge: cache invalidation unavailable\n"); return;
    }
    if (island) invalidate((void *)island, 16);
    vm_address_t page = (vm_address_t)stub & ~(vm_address_t)(vm_page_size - 1);
    if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | VM_PROT_COPY) != KERN_SUCCESS) {
        if (island) vm_deallocate(mach_task_self(), island, vm_page_size);
        say("redwood: ALS registry bridge: code page could not be copied\n");
        return;
    }
    als_backing_registry_id = CFNumberCreate(NULL, kCFNumberSInt64Type, &id);
    if (!als_backing_registry_id) {
        vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
        if (island) vm_deallocate(mach_task_self(), island, vm_page_size);
        return;
    }
    uint32_t immediate = (uint32_t)pages & 0x1fffff;
    uint32_t branch[2] = { 0x90000010 | ((immediate & 3) << 29) | ((immediate >> 2) << 5),
        0x91000210 | ((uint32_t)(target & 4095) << 10) };
    uint64_t pair; memcpy(&pair, branch, sizeof(pair));
    __atomic_store_n((uint64_t *)stub, pair, __ATOMIC_SEQ_CST);
    invalidate(stub, 12);
    vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
    say("redwood: ALS registry bridge: virtual light maps to IOKit ID %llu\n", id);
}

static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display)
{
	struct service *made = calloc(1, sizeof(*made));
	IOHIDServiceClientRef service = NULL;
	CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFStringRef name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	CFNumberRef page_number = number(page), usage_number = number(usage), zero = number(0);
	CFArrayRef pairs;

	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("redwood"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (display) {
		CFDictionarySetValue(properties, CFSTR("DisplayIntegrated"), kCFBooleanTrue);
	}
	/* the dictionary stays: it is what service_copy_property() answers from */
	made->properties = properties;
	for (int attempt = 1; attempt <= 20; attempt++) {
		made->opened = false;
		service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks, NULL, made);
		if (service == NULL) {
			break;
		}
		for (int tenths = 0; tenths < 20 && !made->opened; tenths++) {
			usleep(100000);
		}
		if (made->opened) {
			break;
		}
		say("redwood: input: the event server has not opened \"%s\" (attempt %d): making it again\n", product, attempt);
		IOHIDVirtualServiceClientRemove(service);
		CFRelease(service);
		service = NULL;
	}
	return service;
}

/* One frame of the touch screen: the hand, and under it every finger that is down or has just lifted. */
static void
send_touch(IOHIDServiceClientRef screen, const struct redwood_touch *t)
{
	uint32_t change = t->type == REDWOOD_TOUCH_MOVE ? DIGITIZER_POSITION : DIGITIZER_RANGE | DIGITIZER_TOUCH;
	IOHIDEventRef hand, finger;
	bool any = false;
	unsigned f = t->finger;

	if (f >= MAX_FINGERS || (t->type != REDWOOD_TOUCH_DOWN && !fingers[f].touching)) {
		return;
	}
	fingers[f].touching = t->type != REDWOOD_TOUCH_UP;
	fingers[f].x = t->x / 65535.0;
	fingers[f].y = t->y / 65535.0;
	if (t->type == REDWOOD_TOUCH_DOWN) {
		fingers[f].edge = fingers[f].x < EDGE_SIDE || fingers[f].x > 1 - EDGE_SIDE || fingers[f].y < EDGE_TOP ||
		    fingers[f].y > 1 - EDGE_BOTTOM;
	}
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		any |= fingers[i].touching;
	}

	hand = IOHIDEventCreateDigitizerEvent(NULL, t->time, DIGITIZER_HAND, 0, 0, change & ~DIGITIZER_RANGE, 0, fingers[f].x,
	    fingers[f].y, 0, 0, 0, 0, any, any, 0);
	IOHIDEventSetIntegerValue(hand, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
	IOHIDEventSetIntegerValue(hand, FIELD_IS_BUILT_IN, 1);
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (!fingers[i].touching && i != f) {
			continue;
		}
		finger = IOHIDEventCreateDigitizerFingerEvent(NULL, t->time, i + 1, i + 2,
		    (i == f ? change : 0) | (fingers[i].edge ? DIGITIZER_FROM_EDGE_TIP : 0), fingers[i].x, fingers[i].y, 0,
		    fingers[i].touching ? 1.0 : 0.0, 0, fingers[i].touching, fingers[i].touching, 0);
		IOHIDEventSetIntegerValue(finger, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
		IOHIDEventAppendEvent(hand, finger, 0);
		CFRelease(finger);
	}
	IOHIDVirtualServiceClientDispatchEvent(screen, hand);
	CFRelease(hand);
}

/*
 * Whether the side button is held right now, for our code in SpringBoard (inject_sb.c,
 * lock_long_press()): kept as the state of a Darwin notification, 2 = held, 1 = released
 * (0, what a name nobody has set says, = not known), and set before the event is sent.
 */
static void
publish_lock_button(bool down)
{
	static int token = NOTIFY_TOKEN_INVALID;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.redwood.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return;
	}
	notify_set_state(token, down ? 2 : 1);
}

static void
send_button(IOHIDServiceClientRef buttons, const struct redwood_touch *t)
{
	uint32_t usage = t->finger == REDWOOD_BUTTON_LOCK ? HID_USAGE_POWER : t->finger == REDWOOD_BUTTON_HOME ? HID_USAGE_MENU :
	    t->finger == REDWOOD_BUTTON_VOLUME_UP ? HID_USAGE_VOLUME_UP : t->finger == REDWOOD_BUTTON_VOLUME_DOWN ?
	    HID_USAGE_VOLUME_DOWN : 0;
	IOHIDEventRef event;

	if (usage == 0) {
		return;
	}
	if (t->finger == REDWOOD_BUTTON_LOCK) {
		publish_lock_button(t->type == REDWOOD_BUTTON_DOWN);
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, t->time, HID_PAGE_CONSUMER, usage, t->type == REDWOOD_BUTTON_DOWN, 0);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(buttons, event);
	CFRelease(event);
}

/*
 * Boot-arg touch_lat=1: a line for every touch sample, "tl: i TYPE posted US read US sent US" -- when
 * the kernel stamped it, when this thread had it, when the event system had the event -- in
 * microseconds of mach_absolute_time, the kernel's own time (tools/latency.py).
 */
static bool touch_latency;
static mach_timebase_info_data_t timebase;

static uint64_t
micros(uint64_t absolute)
{
	return absolute * timebase.numer / timebase.denom / 1000;
}

/*
 * Tap to Wake with the display off (TOUCH_MODE_WAKE). Picking the phone up grips its curved edges,
 * and every finger down used to press the lock button: lifting it woke it, as if Raise to Wake were
 * on. A tap now has to land away from the side edges and the ends, stay the only finger, barely
 * move, and lift within TAP_WAKE_MS; its lift is what wakes the display. Nothing of it reaches
 * the event system.
 */
#define TAP_WAKE_SIDE   0.08            /* of the width, each side: the curved glass a hand holds */
#define TAP_WAKE_ENDS   0.04            /* of the height, top and bottom */
#define TAP_WAKE_SLOP_X 0.05            /* of the width: about 3 mm */
#define TAP_WAKE_SLOP_Y 0.025           /* of the height: about 4 mm */
#define TAP_WAKE_MS     400

static struct {
	uint32_t down;                  /* the fingers down while the display is off */
	int finger;                     /* the finger whose tap may wake it, -1 none */
	const char *spoiled;            /* why it will not (NULL: it may) */
	uint64_t at;
	uint32_t x, y;
} tap = { .finger = -1 };

static bool
tap_wakes(const struct redwood_touch *t)
{
	static unsigned said;
	uint32_t bit = 1u << (t->finger & 31);
	const char *why;
	uint64_t ms;

	if (t->type == REDWOOD_TOUCH_DOWN) {
		if (tap.down != 0) {
			tap.spoiled = "two fingers";
		} else {
			tap.finger = (int)t->finger;
			tap.at = t->time;
			tap.x = t->x;
			tap.y = t->y;
			tap.spoiled = t->x < TAP_WAKE_SIDE * 65535 || t->x > (1 - TAP_WAKE_SIDE) * 65535 ||
			    t->y < TAP_WAKE_ENDS * 65535 || t->y > (1 - TAP_WAKE_ENDS) * 65535 ? "an edge" : NULL;
		}
		tap.down |= bit;
		return false;
	}
	if ((int)t->finger != tap.finger) {
		if (t->type == REDWOOD_TOUCH_UP) {
			tap.down &= ~bit;
		}
		return false;
	}
	if ((double)(t->x > tap.x ? t->x - tap.x : tap.x - t->x) > TAP_WAKE_SLOP_X * 65535 ||
	    (double)(t->y > tap.y ? t->y - tap.y : tap.y - t->y) > TAP_WAKE_SLOP_Y * 65535) {
		tap.spoiled = tap.spoiled ? tap.spoiled : "moved";
	}
	if (t->type != REDWOOD_TOUCH_UP) {
		return false;
	}
	tap.down &= ~bit;
	tap.finger = -1;
	ms = (micros(t->time) - micros(tap.at)) / 1000;
	why = tap.spoiled ? tap.spoiled : ms > TAP_WAKE_MS ? "held" : NULL;
	if (said++ < 200) {
		say("redwood: input: tap to wake: %s (%llu ms)\n", why ? why : "wakes", (unsigned long long)ms);
	}
	return why == NULL;
}

static void *
input_thread(__unused void *arg)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef screen = NULL, buttons = NULL;
	struct redwood_touch t;
	unsigned count = 0;
	int device;

	pthread_setname_np("redwood input");
	{
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
			touch_latency = strstr(arguments, "touch_lat=1") != NULL;
		}
		mach_timebase_info(&timebase);
	}
	device = open(REDWOOD_TOUCH_DEVICE, O_RDONLY);
	if (device < 0) {
		say("redwood: input: %s: %s\n", REDWOOD_TOUCH_DEVICE, strerror(errno));
		return NULL;
	}
	sleep(3);                       /* let backboardd get as far as starting its event server */
	for (unsigned i = 0; screen == NULL && i < sizeof(types) / sizeof(types[0]); i++) {
		/* this waits until the server (this very program) answers */
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
		if (client == NULL) {
			say("redwood: input: no HID client of type %d\n", types[i]);
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client, dispatch_queue_create("redwood.input", NULL));
		screen = make_service(client, "Redwood touch screen", HID_PAGE_DIGITIZER, HID_USAGE_TOUCH_SCREEN, true);
		if (screen == NULL) {
			say("redwood: input: a HID client of type %d may not create services\n", types[i]);
		}
	}
	if (screen != NULL) {
		buttons = make_service(client, "Redwood buttons", HID_PAGE_CONSUMER, HID_USAGE_CONSUMER_CONTROL, false);
		idle_buttons = buttons;
	}
	say("redwood: input: touch screen service %p, buttons %p\n", (void *)screen, (void *)buttons);
	dispatch_semaphore_signal(input_services_made); /* see wait_for_als_arrival() */
	if (screen != NULL) {
		redwood_sensors_client(client);  /* the sensors' services on the same client (inject_sensors.c) */
	}
	if (screen == NULL) {
		return NULL;
	}

	while (read(device, &t, sizeof(t)) == (ssize_t)sizeof(t)) {
		uint64_t read_at = mach_absolute_time();
		static uint64_t lat_checked;

		/* kern.redwood.touch_lat (live; boot-arg touch_lat=1 as before): looked at once a second at most */
		if (read_at - lat_checked > 24000000ULL) {
			uint32_t live = 0;
			size_t live_size = sizeof(live);

			lat_checked = read_at;
			if (sysctlbyname("kern.redwood.touch_lat", &live, &live_size, NULL, 0) == 0) {
				static int boot_value = -1;

				if (boot_value < 0) {
					boot_value = touch_latency;
				}
				touch_latency = boot_value || live;
			}
		}

		last_input_at = read_at;        /* (the idle timer below) */

		if (count++ < 4) {
			say("redwood: input: sample type %u finger %u at %u %u\n", t.type, t.finger, t.x, t.y);
		}
		if (t.type > REDWOOD_TOUCH_UP) {
			if (buttons != NULL) {
				send_button(buttons, &t);
			}
		} else if ((touch_mode & 0xff) == TOUCH_MODE_WAKE && buttons != NULL &&
		    !(t.finger < MAX_FINGERS && fingers[t.finger].touching)) {
			/*
			 * The display is off and a tap is to wake it (tap_wakes() above). The lock button is
			 * what wakes it here. (A finger already down when the display went off still ends
			 * through send_touch below.)
			 */
			if (tap_wakes(&t)) {
				struct redwood_touch press = { .time = t.time, .type = REDWOOD_BUTTON_DOWN, .finger = REDWOOD_BUTTON_LOCK };

				send_button(buttons, &press);
				press.type = REDWOOD_BUTTON_UP;
				send_button(buttons, &press);
			}
		} else {
			/* the display is on: forget the touches of its display-off time */
			tap.down = 0;
			tap.finger = -1;
			send_touch(screen, &t);
			if (touch_latency) {
				say("tl: i %u posted %llu read %llu sent %llu\n", t.type, micros(t.time), micros(read_at),
				    micros(mach_absolute_time()));
			}
		}
	}
	say("redwood: input: %s: %s\n", REDWOOD_TOUCH_DEVICE, strerror(errno));
	return NULL;
}

/*
 * The idle timer (B, 2026-11-07), a safety net since 2026-12-10. SpringBoard's own did not fire on this phone: first
 * its AttentionAwareness client was refused (my_value_for_entitlement() above), then something reset it every second
 * (telephony_idle_fix() in inject_sb.c). It works now, and dims the display before it locks. This one only acts where
 * that fails: it must come later, as a lock press after SpringBoard's own would wake the display again. With the
 * display on and no touch or button for
 *   idle_lock_s (default 30) seconds after a wake nobody touched (SpringBoard's own: about 20), or
 *   Auto-Lock's time (Settings: maxInactivity in EffectiveUserSettings; "Never" leaves it on) and IDLE_GRACE_S when
 *   touched since,
 * the lock button is pressed, as the user would. Unlocked, not while the speakers have had sound in the last 5 s
 * (kern.redwood.snd_quiet_ms), so a video or music keeps the screen on.
 * Boot-arg idle_lock=0 off, 1 only an untouched wake (lock_s), 2 also
 * Auto-Lock when in use (default, user request 2026-11-20). /var/jb/etc/redwood-idle.conf "mode=N" overrides it at every wake.
 */
#define IDLE_GRACE_S 10                         /* after Auto-Lock's time, for SpringBoard's own timer to act first */

static int
auto_lock_seconds(void)
{
	static const char *path = "/var/mobile/Library/UserConfigurationProfiles/EffectiveUserSettings.plist";
	int seconds = 60;
	CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
	CFReadStreamRef stream = url ? CFReadStreamCreateWithFile(NULL, url) : NULL;

	if (stream != NULL && CFReadStreamOpen(stream)) {
		CFPropertyListRef plist = CFPropertyListCreateWithStream(NULL, stream, 0, kCFPropertyListImmutable, NULL, NULL);

		if (plist != NULL && CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
			CFDictionaryRef values = CFDictionaryGetValue(plist, CFSTR("restrictedValue"));
			CFDictionaryRef inactivity = values && CFGetTypeID(values) == CFDictionaryGetTypeID() ?
			    CFDictionaryGetValue(values, CFSTR("maxInactivity")) : NULL;
			CFNumberRef value = inactivity && CFGetTypeID(inactivity) == CFDictionaryGetTypeID() ?
			    CFDictionaryGetValue(inactivity, CFSTR("value")) : NULL;

			if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
				CFNumberGetValue(value, kCFNumberIntType, &seconds);
			}
		}
		if (plist != NULL) {
			CFRelease(plist);
		}
		CFReadStreamClose(stream);
	}
	if (stream != NULL) {
		CFRelease(stream);
	}
	if (url != NULL) {
		CFRelease(url);
	}
	return seconds;
}

static void *
idle_thread(__unused void *argument)
{
	int lock_s = 30, auto_s = 60, mode = 2;     /* user 2026-11-20: sleep on lock screen and unlocked */
	bool follow_sb = true;                      /* idle_aw=0: an app keeping the screen awake is not asked */
	uint64_t woke_at = 0;
	int aod_token = NOTIFY_TOKEN_INVALID;
	bool was_on = false, booted = false;
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	pthread_setname_np("redwood idle");
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		const char *at = strstr(arguments, "idle_lock_s="), *mode_at = strstr(arguments, "idle_lock=");

		if (mode_at != NULL && (mode_at == arguments || mode_at[-1] == ' ')) {
			mode = atoi(mode_at + 10);
		}
		if (at != NULL && atoi(at + 12) >= 3) {
			lock_s = atoi(at + 12);
		}
		if ((at = strstr(arguments, "idle_aw=0")) != NULL && (at == arguments || at[-1] == ' ')) {
			follow_sb = false;
		}
	}
	if (mode == 0) {
		return NULL;                    /* idle_lock=0: iOS's own idle timer alone */
	}
	(void)notify_register_check(RW_AOD_SERVICE_STATUS, &aod_token);
	say("redwood: idle timer (idle_lock=%d): %d s after a wake with no touch%s\n", mode, lock_s,
	    mode >= 2 ? ", after Auto-Lock's time once touched" : "");
	for (;;) {
		uint64_t now, idle_ns, locked = 0, input_at;
		bool on;
		int limit, quiet = -1;
		size_t len = sizeof(quiet);

		sleep(1);
		if (follow_sb) {
			(void)follow_springboard_idle_timer();
		}
		/* (the clock read AFTER the sleep: read before it, a touch during the sleep was "newer than now" and the
		 * unsigned difference wrapped to a huge idle time -- touching locked the phone) */
		now = mach_absolute_time();
		booted |= touch_mode != 0;      /* (0 before the window server has said anything) */
		/* touch detection mode: 0xfe/0xff the display off; 0x1/0x101 the lock screen (pocket touches); 0 unlocked */
		on = (touch_mode & 0xff) != TOUCH_MODE_WAKE && (touch_mode & 0xff) != TOUCH_MODE_OFF && booted;
		uint64_t aod_flags = 0;
		bool aod_inactive = aod_token != NOTIFY_TOKEN_INVALID &&
		    notify_get_state(aod_token, &aod_flags) == NOTIFY_STATUS_OK && rw_aod_idle_suppressed(aod_flags);
		if (!on || aod_inactive) {
			/* AOD may keep touch/displayStatus on: another lock press can wake it. */
			was_on = false;
			continue;
		}
		if (!was_on) {                  /* the display just came on: count from here, Auto-Lock read again */
			was_on = true;
			last_input_at = woke_at = now;
			auto_s = auto_lock_seconds();
			/* /var/jb/etc/redwood-idle.conf "mode=0|1|2" switches it without a rebuild, read at every wake */
			{
				FILE *f = fopen("/var/jb/etc/redwood-idle.conf", "r");
				char b[32] = "";
				if (f != NULL) {
					size_t n = fread(b, 1, sizeof(b) - 1, f);
					fclose(f);
					b[n] = 0;
					char *p = strstr(b, "mode=");
					if (p != NULL && p[5] >= '0' && p[5] <= '2') {
						mode = p[5] - '0';
					}
				}
			}
			continue;
		}
		/*
		 * SpringBoard's lock state (com.apple.springboard.lockstate) stayed 1 after unlocking here, so it is not
		 * used: woken and not touched since -> lock_s (a glance, a wake in the pocket); touched since -> Auto-Lock.
		 */
		locked = last_input_at <= woke_at;
		if (mode == 0) {
			continue;                       /* (redwood-idle.conf mode=0: off) */
		}
		if (!locked && mode < 2) {
			continue;                       /* idle_lock=1: only a wake that nobody touched */
		}
		limit = locked ? lock_s : auto_s;
		if (!locked && (limit <= 0 || limit > 24 * 3600)) {
			continue;                       /* Auto-Lock: Never */
		}
		if (!locked) {
			limit += IDLE_GRACE_S;
		}
		if (!locked && sysctlbyname("kern.redwood.snd_quiet_ms", &quiet, &len, NULL, 0) == 0 && quiet >= 0 &&
		    quiet < 5000) {
			last_input_at = now;            /* sound playing: as if touched */
			continue;
		}
		if (!locked && follow_sb && !springboard_wants_timeout()) {
			/* an app keeps the screen awake (SpringBoard suspended its own idle timer): as iOS, no Auto-Lock.
			 * (Not for a wake nobody touched: a wake in the pocket still goes dark after lock_s.) */
			last_input_at = now;
			continue;
		}
		input_at = last_input_at;
		idle_ns = input_at >= now ? 0 : (now - input_at) * timebase.numer / timebase.denom;
		if (idle_ns >= (uint64_t)limit * NSEC_PER_SEC && idle_buttons != NULL) {
			struct redwood_touch press = { .time = now, .type = REDWOOD_BUTTON_DOWN, .finger = REDWOOD_BUTTON_LOCK };

			say("redwood: idle timer: %d s without a touch %s: the display off\n", limit, locked ? "since the wake" :
			    "(Auto-Lock), and SpringBoard has not locked");
			send_button(idle_buttons, &press);
			press.type = REDWOOD_BUTTON_UP;
			send_button(idle_buttons, &press);
			last_input_at = now;
		}
	}
	return NULL;
}

static void
input_start(void)
{
	pthread_t thread;

	input_services_made = dispatch_semaphore_create(0);
	if (pthread_create(&thread, NULL, input_thread, NULL) == 0) {
		pthread_detach(thread);
	}
	if (pthread_create(&thread, NULL, idle_thread, NULL) == 0) {
		pthread_detach(thread);
	}
}

/* ---- containermanagerd ---------------------------------------------------------------------------- */

static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
container_manager_fixes(void)
{
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1c3ea6298UL + slide) {
		say("redwood: +[MCMUserIdentityCache personasAreSupported]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)personas_are_supported);
	say("redwood: container manager: no personas\n");
}

/* ---------------------------------------------------------------------------------------------- */

/*
 * An OpenGL ES implementation for CoreAnimation (src/eagl.c, Mesa behind it): loaded, it puts
 * itself behind EAGLContext, and the renderer the server then gets is the OpenGL ES one. That
 * is worth it where a GPU does the drawing, and only there: on the phone, when the kernel has
 * started the GPU and keeps it (boot-arg gpu=1), which the service RedwoodGPU says (it is there
 * before the first program runs, or not at all). Everywhere else -- QEMU, a run without the
 * boot-arg, a phone without the GPU's firmware in the image, a GPU that did not start --
 * nothing is loaded, and CoreAnimation draws with its own software renderer as in an image
 * without the library.
 * Boot-arg gl=0: not even with a GPU; gl=1: also without one, by Mesa's software driver (slow;
 * for working on eagl.c in QEMU).
 */
static void
opengl_es(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;
	void *library;
	int wanted = -1, told = 0;

	if (access(REDWOOD_GL, R_OK) != 0) {
		return;                                 /* (an image built without it) */
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		functions_said_yes(arguments);
		compile_shaders_said = strstr(arguments, "glcompile=1") != NULL;
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				wanted = argument[3] != '0';
				told = 1;
			}
		}
	}
	if (wanted < 0) {
		gpu = IOServiceGetMatchingService(0, IOServiceMatching("RedwoodGPU"));
		if (gpu == 0) {
			/* the Exynos phone's Mali-G77 (boot-arg mali=1: iokit/Kernel/RedwoodMali.cpp), Mesa's panfrost */
			gpu = IOServiceGetMatchingService(0, IOServiceMatching("RedwoodMali"));
		}
		wanted = gpu != 0;
		if (gpu != 0) {
			IOObjectRelease(gpu);
		}
	}
	if (!wanted) {
		say("redwood: %s: CoreAnimation keeps its software renderer\n", told ? "gl=0" : "no GPU to draw with");
		return;
	}
	if ((library = dlopen(REDWOOD_GL, RTLD_NOW)) == NULL) {
		say("redwood: %s: %s\n", REDWOOD_GL, dlerror());
		return;
	}
	gl_loaded = 1;
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(library,
	    "redwood_gl_function_values");
	gl_function_refused = (void (*)(unsigned))dlsym(library, "redwood_gl_function_refused");
}


/* Camera.app resets to rear Photo. The native S20 lens adapter chooses the
 * user's preferred 0.9x ultra-wide route independently of front/rear selection. */
static IMP camera_read_prefs_original;

static BOOL
camera_read_prefs(id self, SEL selector, id overrides, long emulation, BOOL call_active, BOOL *should_reset)
{
	CFStringRef app = CFSTR("com.apple.camera");
	CFDateRef until = CFPreferencesCopyAppValue(CFSTR("CAMUserPreferenceResetTimeoutDate"), app);
	CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();

	if (until == NULL || CFGetTypeID(until) != CFDateGetTypeID() || CFDateGetAbsoluteTime(until) <= now) {
		int rear = 0, photo = 0;
		CFNumberRef device = CFNumberCreate(NULL, kCFNumberIntType, &rear), mode = CFNumberCreate(NULL, kCFNumberIntType, &photo);
		CFDateRef later = CFDateCreate(NULL, now + 600);

		CFPreferencesSetAppValue(CFSTR("CAMUserPreferenceCaptureDevice"), device, app);
		CFPreferencesSetAppValue(CFSTR("CAMUserPreferenceCaptureMode"), mode, app);
		CFPreferencesSetAppValue(CFSTR("CAMUserPreferenceResetTimeoutDate"), later, app);
		CFPreferencesAppSynchronize(app);
		CFRelease(device);
		CFRelease(mode);
		CFRelease(later);
		say("redwood: Camera: its reset was due: the rear camera and Photo instead\n");
	}
	if (until != NULL) {
		CFRelease(until);
	}
	return ((BOOL (*)(id, SEL, id, long, BOOL, BOOL *))camera_read_prefs_original)(self, selector, overrides, emulation, call_active,
	    should_reset);
}

static void
camera_rear_by_default(void)
{
	Class c = objc_getClass("CAMUserPreferences");
	Method m = c != Nil ? class_getInstanceMethod(c,
	    sel_registerName("readPreferencesWithOverrides:emulationMode:callActive:shouldResetCaptureConfiguration:")) : NULL;

	if (m == NULL) {
		say("redwood: Camera: no -[CAMUserPreferences readPreferencesWithOverrides:...]: the camera's defaults left alone\n");
		return;
	}
	camera_read_prefs_original = method_setImplementation(m, (IMP)camera_read_prefs);
	say("redwood: Camera: opens on the rear camera in Photo after its reset time\n");
}

#include "statusbar_shift.h"
#include "promotion.h"          /* Settings > Display & Brightness > ProMotion: 60, or iOS's own ProMotion when on */

__attribute__((constructor))
static void
redwood_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);

	if (name == NULL || cache == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	if (strcmp(name, "Camera") == 0) {
		camera_rear_by_default();
	}
	/* the call hooks live outside the boot image (A, 2026-11-14), so they change without a reboot:
	 * /var/jb/redwood/lib/libredwood-calls.dylib (userland/src/calls_tweak.c), in the Phone app and the call screen */
	if (strcmp(name, "MobilePhone") == 0 || strcmp(name, "InCallService") == 0) {
		if (dlopen("/var/jb/redwood/lib/libredwood-calls.dylib", RTLD_NOW) == NULL) {
			say("redwood: %s: no call hooks (%s)\n", name, dlerror());
		}
	}
	if (strcmp(name, "backboardd") == 0) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		/*
		 * Boot-arg ca_vbl=1: CoreAnimation's frame clock from the display driver's refresh
		 * notifications. QuartzCore takes them (IOMobileFramebufferEnableVSyncNotifications) only on
		 * the phones with an A7 to A10, or when CA_FORCE_TIMER is in the environment
		 * (CADeviceUseVBL()); on the iPhone X it runs a timer of its own instead (CADisplayTimer),
		 * whose phase it would set from the frame timings of a display driver this one is not.
		 */
		/*
		 * CoreAnimation's frame clock at the panel's rate (A, 2026-11-14). The driver publishes 120 Hz in TimingElements,
		 * but the window server's own clock stayed at 60 (CADisplay.refreshRate 0.016667 asked from a process, with the
		 * panel scanning 120): it went to 120 only with CA_HEARTBEAT_RATE=120 (docs/devices/x1slte/display.md, the FHD+/120
		 * retest). fb_mode 1 and 3 run the panel at 120; caenv=CA_HEARTBEAT_RATE=N (below) overrides. The ProMotion
		 * switch (src/promotion.h) has set its own already, which this leaves alone: 60 when off, 240 with QuartzCore's
		 * ProMotion gate when on. 120 is for when the gate could not be set.
		 */
		promotion_start();
		if (getenv("CA_HEARTBEAT_RATE") == NULL && promotion_panel_120()) {
			setenv("CA_HEARTBEAT_RATE", "120", 1);
			say("redwood: CoreAnimation's frame clock at 120 a second (CA_HEARTBEAT_RATE, a 120 Hz panel fb_mode)\n");
		}
		size = sizeof(arguments) - 1;
		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "ca_vbl=1") != NULL) {
			setenv("CA_FORCE_TIMER", "1", 1);
			say("redwood: ca_vbl=1: CoreAnimation is to take the display driver's refresh notifications\n");
		}
		/*
		 * Boot-arg caenv=NAME=VALUE (as many as wanted): into the window server's environment, for
		 * CoreAnimation's own switches (CA_LOG_TRIPLE_BUFFERING=1, CA_FORCE_DOUBLE_BUFFERING=1 ...).
		 */
		for (const char *argument = arguments; (argument = strstr(argument, "caenv=")) != NULL; argument += 6) {
			char setting[128];
			size_t length = strcspn(argument + 6, " ");
			char *equals;

			if ((argument != arguments && argument[-1] != ' ') || length == 0 || length >= sizeof(setting)) {
				continue;
			}
			memcpy(setting, argument + 6, length);
			setting[length] = 0;
			if ((equals = strchr(setting, '=')) != NULL) {
				*equals = 0;
				setenv(setting, equals + 1, 1);
				say("redwood: caenv: %s=%s for the window server\n", setting, equals + 1);
			}
		}
		brightness_telemetry_fixes();
		opengl_es();
		window_server_fixes();
		attention_fixes(arguments);
		/*
		 * brightness_fixes() is not used for now: with it backboardd no longer took our touch
		 * screen service for its own ("still waiting for a main screen digitizer"), whether the
		 * service was made before or after the touch processing starts. (Most likely it only
		 * moved the start of the event server onto the moment make_service() now knows how to
		 * survive; not tried again since, and until it is, the five seconds stay.)
		 */
		redwood_coremotion_fixes();     /* backboardd also consumes motion; it has no Apple SPU */
		redwood_sensors_early();        /* CMDeviceOrientationManager taken over, if the kernel has sensors */
		input_start();
	} else if (strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
	} else if (strcmp(name, "locationd") == 0) {
		redwood_location_fixes();
	} else {
		redwood_coremotion_fixes();     /* every app (INJECT names their folders): CoreMotion without the SPU */
		app_fps_unlock();               /* 120 Hz: the ProMotion opt-in QuartzCore looks for */
		promotion_client(0);            /* QuartzCore's ProMotion gate where the window server has it */
		statusbar_shift_start();        /* the status bar's left side (src/statusbar_shift.h) */
	}
}
