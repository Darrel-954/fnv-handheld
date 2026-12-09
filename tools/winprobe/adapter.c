#include <d3d9.h>
#include <stdio.h>
int main(void){ IDirect3D9*d=Direct3DCreate9(D3D_SDK_VERSION); D3DADAPTER_IDENTIFIER9 id;
 IDirect3D9_GetAdapterIdentifier(d,0,0,&id); printf("[%s]\n",id.Description); return 0; }
