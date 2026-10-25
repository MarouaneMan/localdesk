/** Draws decoded frames to a canvas as soon as they come out of the decoder. */
export class Renderer {
  private readonly ctx: CanvasRenderingContext2D;

  constructor(private readonly canvas: HTMLCanvasElement) {
    this.ctx = canvas.getContext("2d", { alpha: false })!;
  }

  /** Draws and closes `frame`. Returns true if the canvas size changed. */
  draw(frame: VideoFrame): boolean {
    try {
      const { displayWidth: w, displayHeight: h } = frame;
      // Canvas pixels = video pixels; CSS scales it to fit the screen.
      const resized = this.canvas.width !== w || this.canvas.height !== h;
      if (resized) {
        this.canvas.width = w;
        this.canvas.height = h;
      }
      this.ctx.drawImage(frame, 0, 0);
      return resized;
    } finally {
      frame.close();
    }
  }
}
