"""Exercise WebKitGTK's WebGL context in the diskless test guest."""
from pathlib import Path
import gi

gi.require_version("Gtk", "3.0")
gi.require_version("WebKit2", "4.1")
from gi.repository import GLib, Gtk, WebKit2

window = Gtk.Window()
window.set_default_size(800, 600)
view = WebKit2.WebView()
settings = view.get_settings()
settings.set_enable_webgl(True)
settings.set_hardware_acceleration_policy(WebKit2.HardwareAccelerationPolicy.ALWAYS)
window.add(view)
window.show_all()


def report(view, _):
    if not (view.get_title() or "").startswith("WEBGL "):
        return
    for process in Path("/proc").glob("[0-9]*"):
        try:
            name = (process / "comm").read_text().strip()
            if name.startswith("WebKit"):
                for fd in (process / "fd").iterdir():
                    if str(fd.readlink()).startswith("/dev/dri/"):
                        print("WEBKIT DRM", name, fd.readlink(), flush=True)
        except OSError:
            continue
    print(view.get_title(), flush=True)
    GLib.timeout_add_seconds(3, Gtk.main_quit)


view.connect("notify::title", report)
view.load_html("""<style>body{margin:0}</style><canvas width="640" height="480"></canvas><script>
try {
    const gl = document.querySelector('canvas').getContext('webgl', {antialias:false});
    if (!gl) throw Error('WebGL unavailable');
    const program = gl.createProgram();
    function attach(type, code) {
        const shader = gl.createShader(type);
        gl.shaderSource(shader, code);
        gl.compileShader(shader);
        if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS))
            throw Error(gl.getShaderInfoLog(shader));
        gl.attachShader(program, shader);
    }
    attach(gl.VERTEX_SHADER, 'attribute vec2 p;void main(){gl_Position=vec4(p,0.,1.);}');
    attach(gl.FRAGMENT_SHADER, 'void main(){gl_FragColor=vec4(0.,1.,0.,1.);}');
    gl.linkProgram(program);
    if (!gl.getProgramParameter(program, gl.LINK_STATUS)) throw Error('link');
    gl.useProgram(program);
    const p = gl.getAttribLocation(program, 'p');
    gl.bindBuffer(gl.ARRAY_BUFFER, gl.createBuffer());
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1,-1,1,-1,0,1]), gl.STATIC_DRAW);
    gl.vertexAttribPointer(p,2,gl.FLOAT,false,0,0);
    gl.enableVertexAttribArray(p);
    function drawAndRead() {
        gl.clearColor(0,0,1,1);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.drawArrays(gl.TRIANGLES,0,3);
        const error = gl.getError();
        if (error) throw Error("draw failed " + error);
        const pixel = new Uint8Array(4);
        function sample(x,y) {
            gl.readPixels(x,y,1,1,gl.RGBA,gl.UNSIGNED_BYTE,pixel);
            return [gl.getError(), ...pixel].join(",");
        }
        return sample(320,240) + "/" + sample(639,479);
    }
    const canvas = drawAndRead();
    gl.bindFramebuffer(gl.FRAMEBUFFER,gl.createFramebuffer());
    gl.bindTexture(gl.TEXTURE_2D,gl.createTexture());
    gl.texImage2D(gl.TEXTURE_2D,0,gl.RGBA,640,480,0,gl.RGBA,gl.UNSIGNED_BYTE,null);
    gl.framebufferTexture2D(gl.FRAMEBUFFER,gl.COLOR_ATTACHMENT0,gl.TEXTURE_2D,
                            gl.getParameter(gl.TEXTURE_BINDING_2D),0);
    if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE)
        throw Error("incomplete framebuffer");
    const readback = canvas + " fbo=" + drawAndRead();
    gl.bindFramebuffer(gl.FRAMEBUFFER,null);
    const ext = gl.getExtension('WEBGL_debug_renderer_info');
    document.title = 'WEBGL DRAW ' + readback + ' ' + gl.getParameter(ext ? ext.UNMASKED_RENDERER_WEBGL : gl.RENDERER);
} catch (e) { document.title = 'WEBGL FAIL ' + e; }
</script>""", None)
Gtk.main()
