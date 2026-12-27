// Cover carousel: downloads GameTDB full covers and draws them as 3D cases.
#pragma once
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
void carouselInit(int count);
void carouselSetGame(int i, const char *id6, SDL_Texture *icon);
void carouselDraw(SDL_Renderer *ren, int sel);
void carouselStop(void); // stops downloading; drawing again restarts it
void carouselPlay(int sel); // case opens, disc lifts out and spins
int carouselPlaying(void);
int carouselDone(void);
void carouselSkip(void);
void carouselReset(void);
void carouselSetFont(TTF_Font *f); // used for the lettering on the stand-in disc
void carouselPrepare(SDL_Renderer *ren, int sel); // turn finished covers into textures, without drawing
int carouselReadyAround(int sel, int radius);
