// Writes a body's atlases: the body is drawn laid out like its texture, and each texel takes the position of the
// skin there, now and a frame ago

struct Vertex
{
	float4 Position : SV_POSITION0;
	float4 WorldPosition : POSITION1;
	float4 PreviousWorldPosition : POSITION2;
};

struct Atlases
{
	float4 Position : SV_Target0;
	float4 Previous : SV_Target1;
};

Atlases main(Vertex input, bool front : SV_IsFrontFace)
{
	Atlases atlases;
	// Drawn this way a triangle faces front where the texture lies on it as seen from outside
	atlases.Position = float4(input.WorldPosition.xyz, front ? 1.0 : 2.0);
	atlases.Previous = float4(input.PreviousWorldPosition.xyz, 1.0);
	return atlases;
}
