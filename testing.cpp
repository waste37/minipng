#include "image.h"
#include <iostream>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include <SDL2/SDL.h>

int launch(png::image &img) {

    if (SDL_Init(SDL_INIT_EVERYTHING))
        exit(1);

    SDL_Window *window = SDL_CreateWindow(
        "Texture Streaming",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        img.width, img.height,
        SDL_WINDOW_SHOWN
    );
    if (window == NULL)
        exit(2);

    SDL_Renderer *renderer = SDL_CreateRenderer( window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC );
    if (renderer == NULL)
        exit(3);

    SDL_Event   ev;
    int         window_running = 1;

    SDL_Texture *texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STATIC, img.width, img.height);
    SDL_UpdateTexture(texture, NULL, img.data.data(), img.width * img.channels);

    while (window_running) {
        while (SDL_PollEvent(&ev) != 0) {
            if (ev.type == SDL_QUIT) window_running = 0;
        }
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0xff);
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
        SDL_RenderClear(renderer);
        SDL_RenderCopy(renderer, texture, NULL, NULL);
        SDL_RenderPresent(renderer);
    }

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    

    return 0;
}

int main(int argc, char **argv) {
    png::image img{};
    if (!png::load(argv[1], img, png::pixel_format::RGB)) return 1;
    std::cout << "loaded image of " << img.width << "x" << img.height << "pixels with " << img.channels << "\n";
    return launch(img);
}

int main2() {
    png::image img{
        .width = 10,
        .height = 10,
        .bit_depth = 8,
        .channels = 3,
        .data = {}
    };
    std::fill(img.data.begin(), img.data.end(), 0xff);

    png::store("crap.png", img);

    std::cout << "loaded image of " << img.width << "x" << img.height << "pixels with " << img.channels << "\n";
    return launch(img);
}
